#include <typeinfo>
#include <cstdio>
#include "runtime/java_object.h"
#include "utils/logger.h"
#include "dex/dex_bundle.h"
#include "dex/jar_reader.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef VOID
#endif

#include "runtime/java_string.h"
#include "utils/crypto_utils.h"
#include "utils/file_utils.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

JavaObject* object(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

std::string defaultLocaleTag() {
#ifdef _WIN32
    wchar_t locale_name[LOCALE_NAME_MAX_LENGTH]{};
    const int length = GetUserDefaultLocaleName(locale_name, LOCALE_NAME_MAX_LENGTH);
    if (length > 1) {
        const int byte_count = WideCharToMultiByte(CP_UTF8, 0, locale_name, length - 1,
                                                    nullptr, 0, nullptr, nullptr);
        if (byte_count > 0) {
            std::string tag(static_cast<size_t>(byte_count), '\0');
            WideCharToMultiByte(CP_UTF8, 0, locale_name, length - 1, tag.data(), byte_count,
                                nullptr, nullptr);
            return tag;
        }
    }
#endif
    return "en-US";
}

void setLocaleFields(JavaObject& locale, const std::string& tag) {
    std::string language = tag;
    std::string region;
    const auto separator = tag.find('-');
    if (separator != std::string::npos) {
        language = tag.substr(0, separator);
        const auto region_begin = tag.find('-', separator + 1);
        if (region_begin == std::string::npos) {
            region = tag.substr(separator + 1);
        } else {
            const auto candidate = tag.substr(separator + 1, region_begin - separator - 1);
            if (candidate.size() == 2 || candidate.size() == 3) region = candidate;
        }
    }
    std::string legacy = language;
    if (!region.empty()) legacy += "_" + region;
    locale.setField("language", Value::makeString(language));
    locale.setField("country", Value::makeString(region));
    locale.setField("variant", Value::makeString(""));
    locale.setField("languageTag", Value::makeString(tag.empty() ? "und" : tag));
    locale.setField("toString", Value::makeString(legacy));
}

Value boxedNumber(const Value& value) {
    const auto* object = static_cast<JavaObject*>(value.asObject());
    if (object != nullptr) {
        auto unboxed = object->getField("value");
        if (unboxed.type != ValueType::VOID) return unboxed;
    }
    return value;
}

Value formatDate(InterpreterHost& host, const std::vector<Value>& args,
                 const std::string&, const std::string&) {
    const auto* formatter = static_cast<JavaObject*>(arg(args, 0).asObject());
    const auto* date = static_cast<JavaObject*>(arg(args, 1).asObject());
    if (!date) {
        host.throwException("Ljava/lang/NullPointerException;", "DateFormat date");
        return Value();
    }
    const auto millis = date->getField("time").asLong();
    const auto seconds = static_cast<std::time_t>(millis / 1000 - (millis % 1000 < 0));
    std::tm local{};
#if defined(_WIN32)
    const bool valid = localtime_s(&local, &seconds) == 0;
#else
    const bool valid = localtime_r(&seconds, &local) != nullptr;
#endif
    if (!valid) {
        host.throwException("Ljava/lang/IllegalArgumentException;", "Date is outside the host calendar range");
        return Value();
    }

    const auto pattern = javaStringOf(formatter->getField("pattern"));
    const std::pair<char, int> calendar[] = {
        {'y', local.tm_year + 1900}, {'M', local.tm_mon + 1}, {'d', local.tm_mday},
        {'H', local.tm_hour}, {'m', local.tm_min}, {'s', local.tm_sec},
        {'S', static_cast<int>((millis % 1000 + 1000) % 1000)},
    };
    std::string output;
    bool literal = false;
    for (size_t i = 0; i < pattern.size();) {
        const char symbol = pattern[i++];
        if (symbol == '\'') {
            if (i < pattern.size() && pattern[i] == '\'') {
                output.push_back(symbol);
                ++i;
            } else literal = !literal;
            continue;
        }
        if (literal || !((symbol >= 'a' && symbol <= 'z') || (symbol >= 'A' && symbol <= 'Z'))) {
            output.push_back(symbol);
            continue;
        }
        const size_t first = i - 1;
        while (i < pattern.size() && pattern[i] == symbol) ++i;
        const auto width = i - first;
        const auto field = std::find_if(std::begin(calendar), std::end(calendar),
                                       [symbol](const auto& value) { return value.first == symbol; });
        if (field == std::end(calendar) || (symbol == 'M' && width > 2)) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Unsupported SimpleDateFormat pattern letter");
            return Value();
        }
        const auto digits = std::to_string(symbol == 'y' && width == 2 ? field->second % 100 : field->second);
        if (width > digits.size()) output.append(width - digits.size(), '0');
        output += digits;
    }
    if (literal) {
        host.throwException("Ljava/lang/IllegalArgumentException;", "Unterminated SimpleDateFormat literal");
        return Value();
    }
    return Value::makeString(output);
}

// 取两个实参中"更宽"的数值类型
enum class NumberKind { Int, Long, Float, Double };

constexpr char kByteArrayInputStream[] = "Ljava/io/ByteArrayInputStream;";

class BufferedInputStream : public JavaObject {
public:
    explicit BufferedInputStream(std::string bytes)
        : JavaObject(kByteArrayInputStream), bytes(std::move(bytes)) {}

    std::string bytes;
    size_t position = 0;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(BufferedInputStream);
    }
};

constexpr char kStringReader[] = "Ljava/io/StringReader;";

class StringReader : public JavaObject {
public:
    StringReader() : JavaObject(kStringReader) {}
    std::u16string data;
    size_t position = 0;
    size_t mark = 0;
    bool closed = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(StringReader);
    }
};

constexpr char kFileInputStream[] = "Ljava/io/FileInputStream;";
constexpr char kFileDescriptor[] = "Ljava/io/FileDescriptor;";
constexpr char kFileOutputStream[] = "Ljava/io/FileOutputStream;";
constexpr char kInputStreamReader[] = "Ljava/io/InputStreamReader;";
constexpr char kBufferedReader[] = "Ljava/io/BufferedReader;";
constexpr char kSQLiteDatabase[] = "Landroid/database/sqlite/SQLiteDatabase;";
constexpr char kFileWriter[] = "Ljava/io/FileWriter;";
constexpr char kBufferedWriter[] = "Ljava/io/BufferedWriter;";
constexpr char kOutputStreamWriter[] = "Ljava/io/OutputStreamWriter;";
constexpr char kWriter[] = "Ljava/io/Writer;";

class JavaFileInputStream final : public JavaObject {
public:
    JavaFileInputStream() : JavaObject(kFileInputStream) {}
    std::string bytes;
    size_t position = 0;
    bool closed = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaFileInputStream);
    }
};

// The descriptor owns the buffered file, not the wrapper. Aliases must share
// both the write position and the invalidation caused by any close().
class JavaFileDescriptor final : public JavaObject {
public:
    JavaFileDescriptor() : JavaObject(kFileDescriptor) {}
    std::string path;
    std::string bytes;
    bool closed = true;

    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return true;
    }
};

class JavaFileOutputStream final : public JavaObject {
public:
    JavaFileOutputStream() : JavaObject(kFileOutputStream) {}
    JavaFileDescriptor* fd = nullptr;

    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(fd);
        return true;
    }
};

class JavaTextReader final : public JavaObject {
public:
    explicit JavaTextReader(const std::string& type) : JavaObject(type) {}
    std::u16string data;
    size_t position = 0;
    size_t mark = 0;
    JavaObject* input = nullptr;
    std::string charset = "UTF-8";
    bool closed = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(input);
        return typeid(*this) == typeid(JavaTextReader);
    }
};

std::tm calendarTime(const JavaObject& calendar) {
    const int64_t millis = calendar.getField("timeInMillis").asLong();
    const auto seconds = static_cast<std::time_t>(millis / 1000 - (millis % 1000 < 0));
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    return local;
}

int64_t calendarMillis(const std::tm& value, int milliseconds) {
    std::tm normalized = value;
    normalized.tm_isdst = -1;
    const auto seconds = std::mktime(&normalized);
    return static_cast<int64_t>(seconds) * 1000 + milliseconds;
}

int calendarField(const std::tm& value, int milliseconds, int field) {
    switch (field) {
        case 0: return 1;
        case 1: return value.tm_year + 1900;
        case 2: return value.tm_mon;
        case 5: return value.tm_mday;
        case 6: return value.tm_yday + 1;
        case 7: return value.tm_wday + 1;
        case 9: return value.tm_hour >= 12;
        case 10: return value.tm_hour % 12;
        case 11: return value.tm_hour;
        case 12: return value.tm_min;
        case 13: return value.tm_sec;
        case 14: return milliseconds;
        default: return 0;
    }
}

void setCalendarField(std::tm& value, int& milliseconds, int field, int setting) {
    switch (field) {
        case 1: value.tm_year = setting - 1900; break;
        case 2: value.tm_mon = setting; break;
        case 5: value.tm_mday = setting; break;
        case 11: value.tm_hour = setting; break;
        case 12: value.tm_min = setting; break;
        case 13: value.tm_sec = setting; break;
        case 14: milliseconds = setting; break;
        default: break;
    }
}

JavaTextReader* textReader(JavaObject* object) {
    return dynamic_cast<JavaTextReader*>(object);
}

std::u16string decodeTextBytes(const std::string& bytes, const std::string& charset) {
    std::string normalized = str::toLower(charset);
    normalized.erase(std::remove(normalized.begin(), normalized.end(), '_'), normalized.end());
    normalized.erase(std::remove(normalized.begin(), normalized.end(), '-'), normalized.end());
    if (normalized == "iso88591" || normalized == "latin1" || normalized == "usascii" ||
        normalized == "ascii") {
        std::u16string decoded;
        decoded.reserve(bytes.size());
        for (const unsigned char byte : bytes) decoded.push_back(byte);
        return decoded;
    }
    if (normalized == "utf16le" || normalized == "utf16be" || normalized == "utf16") {
        std::u16string decoded;
        size_t position = 0;
        bool little_endian = normalized != "utf16be";
        if (bytes.size() >= 2) {
            const auto first = static_cast<unsigned char>(bytes[0]);
            const auto second = static_cast<unsigned char>(bytes[1]);
            if (first == 0xfe && second == 0xff) {
                little_endian = false;
                position = 2;
            } else if (first == 0xff && second == 0xfe) {
                little_endian = true;
                position = 2;
            }
        }
        decoded.reserve((bytes.size() - position) / 2);
        for (; position + 1 < bytes.size(); position += 2) {
            const auto first = static_cast<unsigned char>(bytes[position]);
            const auto second = static_cast<unsigned char>(bytes[position + 1]);
            decoded.push_back(static_cast<char16_t>(little_endian
                ? first | (second << 8) : (first << 8) | second));
        }
        return decoded;
    }
    size_t offset = bytes.size() >= 3 &&
        static_cast<unsigned char>(bytes[0]) == 0xef &&
        static_cast<unsigned char>(bytes[1]) == 0xbb &&
        static_cast<unsigned char>(bytes[2]) == 0xbf ? 3 : 0;
    return str::utf8ToUtf16(bytes.substr(offset));
}

bool canEncodeText(const std::u16string& text, const std::string& charset) {
    const char16_t limit = charset == "US-ASCII" ? 0x7f :
                           charset == "ISO-8859-1" ? 0xff : 0xffff;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto unit = text[i];
        if (unit > limit) return false;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (++i == text.size() || text[i] < 0xdc00 || text[i] > 0xdfff) return false;
        } else if (unit >= 0xdc00 && unit <= 0xdfff) {
            return false;
        }
    }
    if (text.empty() || (charset != "GBK" && charset != "GB2312")) return true;
#ifdef _WIN32
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    const std::wstring wide(text.begin(), text.end());
    BOOL replaced = FALSE;
    const UINT code_page = charset == "GBK" ? 936 : 20936;
    return WideCharToMultiByte(code_page, WC_NO_BEST_FIT_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, &replaced) != 0 && !replaced;
#else
    return std::all_of(text.begin(), text.end(), [](char16_t unit) { return unit <= 0x7f; });
#endif
}

JavaArray* streamBuffer(JavaObject* stream) {
    return dynamic_cast<JavaArray*>(static_cast<JavaObject*>(stream->getField("buf").asObject()));
}

void initByteArrayInputStream(InterpreterHost& host, const std::vector<Value>& args,
                              bool sliced) {
    auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
    auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
    if (buffer == nullptr || buffer->element_type != ValueType::BYTE) {
        host.throwException("Ljava/lang/NullPointerException;", "ByteArrayInputStream buffer");
        return;
    }
    const int64_t size = static_cast<int64_t>(buffer->length());
    const int64_t offset = sliced ? arg(args, 2).asInt() : 0;
    const int64_t length = sliced ? arg(args, 3).asInt() : size;
    if (offset < 0 || length < 0) {
        host.throwException("Ljava/lang/IndexOutOfBoundsException;", "ByteArrayInputStream slice");
        return;
    }
    stream->setField("buf", arg(args, 1));
    stream->setField("pos", Value::makeLong(offset));
    stream->setField("count", Value::makeLong(std::min(size, offset + length)));
}

constexpr char kBufferedOut[] = "Ljava/io/BufferedOutputStream;";
constexpr char kDataOut[] = "Ljava/io/DataOutputStream;";

Value filterOutput(InterpreterHost& host, const std::vector<Value>& args,
                   const std::string& owner, const std::string& name) {
    auto& self = *object(args[0]);
    if (name == "<init>") {
        const auto capacity = args.size() == 3 ? args[2].asInt() : 8192;
        if (capacity <= 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid buffer size");
            return {};
        }
        self.setField("sink", args[1]);
        if (owner == kBufferedOut) {
            auto* pending = host.newArray(ValueType::BYTE, 0);
            if (!pending) return {};
            self.setField("capacity", Value::makeInt(capacity));
            self.setField("pending", Value::makeArray(pending));
        }
        return {};
    }
    if (name == "size") return Value::makeInt(self.getField("written").asInt());
    if (self.getField("closed").asBool()) {
        if (name != "close") host.throwException("Ljava/io/IOException;", "Stream closed");
        return {};
    }
    const auto sink = self.getField("sink");
    const auto* target = object(sink);
    if (!target) {
        host.throwException("Ljava/lang/NullPointerException;", "Output stream");
        return {};
    }
    auto* pending = dynamic_cast<JavaArray*>(object(self.getField("pending")));
    if (owner == kBufferedOut && !pending) {
        host.throwException("Ljava/io/IOException;", "Output buffer unavailable");
        return {};
    }
    const auto drain = [&] {
        if (!pending || pending->bytes.empty()) return;
        host.callMethod(target->class_name, "write", "([BII)V", {sink, Value::makeArray(pending),
                        Value::makeInt(0), Value::makeInt(static_cast<int32_t>(pending->length()))});
        if (!host.callFailed()) pending->bytes.clear();
    };
    if (name == "flush" || name == "close") {
        drain();
        if (!host.callFailed()) host.callMethod(target->class_name, "flush", "()V", {sink});
        if (!host.callFailed() && name == "close") {
            self.setField("closed", Value::makeBool(true));
            host.callMethod(target->class_name, "close", "()V", {sink});
        }
        return {};
    }
    Value data = args[1];
    if (name == "writeBytes") {
        if (data.isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "DataOutputStream string");
            return {};
        }
        const auto text = str::utf8ToUtf16(javaStringOf(data));
        auto* bytes = host.newArray(ValueType::BYTE, text.size());
        if (!bytes) return {};
        for (size_t i = 0; i < text.size(); ++i) bytes->bytes[i] = static_cast<int8_t>(text[i]);
        data = Value::makeArray(bytes);
    }
    const bool single = data.type == ValueType::INT;
    const auto* array = dynamic_cast<JavaArray*>(object(data));
    if (!single && (!array || array->element_type != ValueType::BYTE)) {
        host.throwException("Ljava/lang/NullPointerException;", "Output stream byte array");
        return {};
    }
    const int offset = args.size() == 4 ? args[2].asInt() : 0;
    const int count = args.size() == 4 ? args[3].asInt() : single ? 1 : static_cast<int>(array->length());
    if (offset < 0 || count < 0 || (!single && static_cast<size_t>(offset) + count > array->length())) {
        host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Output stream range");
        return {};
    }
    const auto capacity = self.getField("capacity").asInt();
    if (pending && pending->length() + count > static_cast<size_t>(capacity)) drain();
    if (host.callFailed()) return {};
    if (pending && (single || count < capacity)) {
        if (single) pending->bytes.push_back(static_cast<int8_t>(data.asInt()));
        else pending->bytes.insert(pending->bytes.end(), array->bytes.begin() + offset, array->bytes.begin() + offset + count);
    } else if (single) host.callMethod(target->class_name, "write", "(I)V", {sink, data});
    else host.callMethod(target->class_name, "write", "([BII)V", {sink, data, Value::makeInt(offset), Value::makeInt(count)});
    if (!host.callFailed() && owner == kDataOut) {
        const int written = self.getField("written").asInt();
        self.setField("written", Value::makeInt(written + std::min(count, INT32_MAX - written)));
    }
    return {};
}

NumberKind kindOf(const Value& value) {
    switch (value.type) {
        case ValueType::LONG: return NumberKind::Long;
        case ValueType::FLOAT: return NumberKind::Float;
        case ValueType::DOUBLE: return NumberKind::Double;
        default: return NumberKind::Int;
    }
}

} // namespace

Value localeConstant(InterpreterHost& host, const std::string& name) {
    static const std::unordered_map<std::string, std::string> tags = {
        {"ROOT", ""}, {"ENGLISH", "en"}, {"FRENCH", "fr"}, {"GERMAN", "de"},
        {"ITALIAN", "it"}, {"JAPANESE", "ja"}, {"KOREAN", "ko"}, {"CHINESE", "zh"},
        {"SIMPLIFIED_CHINESE", "zh-CN"}, {"TRADITIONAL_CHINESE", "zh-TW"},
        {"FRANCE", "fr-FR"}, {"GERMANY", "de-DE"}, {"ITALY", "it-IT"},
        {"JAPAN", "ja-JP"}, {"KOREA", "ko-KR"}, {"UK", "en-GB"}, {"US", "en-US"},
        {"CANADA", "en-CA"}, {"CANADA_FRENCH", "fr-CA"}
    };
    const auto tag = tags.find(name);
    if (tag == tags.end()) return {};
    auto* locale = host.newObject("Ljava/util/Locale;");
    if (!locale) return {};
    setLocaleFields(*locale, tag->second);
    return Value::makeObject(locale);
}

bool createReader(InterpreterHost& host, const std::string& type, Value& result) {
    if (type == kStringReader) {
        result = Value::makeObject(host.heap().create<StringReader>());
    } else if (type == kFileInputStream) {
        result = Value::makeObject(host.heap().create<JavaFileInputStream>());
    } else if (type == kFileDescriptor) {
        result = Value::makeObject(host.heap().create<JavaFileDescriptor>());
    } else if (type == kFileOutputStream) {
        result = Value::makeObject(host.heap().create<JavaFileOutputStream>());
    } else if (type == kSQLiteDatabase) {
        result = Value::makeObject(host.newObject(type));
    } else if (type == kInputStreamReader || type == kBufferedReader) {
        result = Value::makeObject(host.heap().create<JavaTextReader>(type));
    } else if (type == kFileWriter || type == kBufferedWriter || type == kOutputStreamWriter ||
               type == kWriter) {
        // Writer 家族：状态全部存在 JavaObject::fields 里（path/append/pending/sink/closed），
        // 所以用普通 newObject 即可，无需派生类型。
        result = Value::makeObject(host.newObject(type));
    } else if (type == "Ljava/util/concurrent/locks/ReentrantLock;") {
        result = Value::makeObject(host.heap().create<JavaReentrantLock>());
    } else if (type == "Ljava/util/zip/ZipFile;" || type == "Ljava/util/zip/ZipEntry;") {
        // ZipFile/ZipEntry 的全部状态放在 JavaObject::fields（zipPath/names/sizes/isDir/...）。
        result = Value::makeObject(host.newObject(type));
    } else if (type == "Ljava/io/File;") {
        result = Value::makeObject(host.newObject(type));
    } else if (type == "Ljava/io/PipedInputStream;") {
        // 管道读端：状态（buf/pos/count/source）全放 JavaObject::fields，
        // 与 ByteArrayInputStream 共用 rare/drain 路径，因此用普通对象即可。
        auto* stream = host.newObject(type);
        stream->setField("buf", Value::makeObject(host.newArray(ValueType::BYTE, 0)));
        stream->setField("pos", Value::makeLong(0));
        stream->setField("count", Value::makeLong(0));
        result = Value::makeObject(stream);
    } else if (type == "Ljava/io/PipedOutputStream;") {
        result = Value::makeObject(host.newObject(type));
    } else if (type == "Ljava/util/concurrent/atomic/AtomicLong;" ||
               type == "Ljava/util/concurrent/atomic/AtomicInteger;" ||
               type == "Ljava/util/concurrent/atomic/AtomicBoolean;" ||
               type == "Ljava/util/concurrent/atomic/AtomicReference;") {
        // 原子类的状态是单个 value 字段。
        result = Value::makeObject(host.newObject(type));
    } else {
        return false;
    }
    return true;
}

Value makeBufferedInputStream(InterpreterHost& host, std::string bytes) {
    auto* stream = host.heap().create<BufferedInputStream>(std::move(bytes));
    if (stream == nullptr) {
        host.throwException("Ljava/lang/OutOfMemoryError;", "InputStream allocation failed");
        return Value();
    }
    return Value::makeObject(stream);
}

// 共享字节输入流：把 String 承载的 body 包成内存输入流，供多个读取方消费。
Value makeSharedInputStream(InterpreterHost& host, const Value& bytes) {
    if (bytes.type != ValueType::STRING) return Value::makeObject(nullptr);
    return makeBufferedInputStream(host, bytes.asString());
}

// 排空"代理管道"形态的输入流（BufferedInputStream / ByteArrayInputStream）。
// 返回 false 表示该对象不是可识别的内存流，调用方应回退到通用读取路径。
bool drainBufferedProxyPipe(JavaObject* stream, std::string& body) {
    if (stream == nullptr) return false;
    // PipedInputStream：只有写端 close 过才"可 drain"，否则返回 false 表示"还没到可读
    // 完整数据的时候"（与探针的语义一致：未 close 时 drain 应返回 false）。
    if (stream->class_name == "Ljava/io/PipedInputStream;") {
        if (!stream->getField("closed").asBool()) return false;
        const auto* buffer = dynamic_cast<const JavaArray*>(object(stream->getField("buf")));
        if (buffer == nullptr) return false;
        const int64_t pos = stream->getField("pos").asLong();
        body.clear();
        for (int64_t index = pos; index < static_cast<int64_t>(buffer->bytes.size()); ++index)
            body.push_back(static_cast<char>(static_cast<uint8_t>(buffer->bytes[static_cast<size_t>(index)])));
        stream->setField("pos", Value::makeLong(static_cast<int64_t>(buffer->bytes.size())));
        return true;
    }
    return drainByteArrayInputStream(stream, body);
}

// Java 的 null 引用：OBJECT 类型且底层指针为空。
bool javaNullReference(const Value& value) {
    return value.type == ValueType::OBJECT && value.asObject() == nullptr;
}

// a.equals(b) 语义：null 规则、String 值比较，对象交给各自的 equals 虚方法，标量按值比较。
bool javaObjectEquals(InterpreterHost& host, const Value& left, const Value& right) {
    (void)host;
    const bool left_null = javaNullReference(left);
    const bool right_null = javaNullReference(right);
    if (left_null || right_null) return left_null && right_null;
    if (left.type == ValueType::OBJECT && right.type == ValueType::OBJECT) {
        const auto* a = static_cast<const JavaObject*>(left.asObject());
        const auto* b = static_cast<const JavaObject*>(right.asObject());
        if (a == nullptr || b == nullptr) return false;
        if (a == b) return true;
        return a->equals(b);
    }
    if (left.type == ValueType::ARRAY || right.type == ValueType::ARRAY) {
        const auto* a = static_cast<const JavaObject*>(left.asObject());
        const auto* b = static_cast<const JavaObject*>(right.asObject());
        if (a == nullptr || b == nullptr) return false;
        return a == b;
    }
    if (left.type != right.type) return false;
    switch (left.type) {
        case ValueType::STRING: return left.asString() == right.asString();
        case ValueType::BOOLEAN: return left.asBool() == right.asBool();
        case ValueType::LONG: return left.asLong() == right.asLong();
        case ValueType::FLOAT: return left.asFloat() == right.asFloat();
        case ValueType::DOUBLE: return left.asDouble() == right.asDouble();
        default: return left.asInt() == right.asInt();
    }
}

// Java hashCode 语义：对象用虚方法（String 实现为内容哈希），标量按值。
int32_t javaObjectHash(InterpreterHost& host, const Value& value) {
    (void)host;
    switch (value.type) {
        case ValueType::OBJECT: {
            const auto* object = static_cast<const JavaObject*>(value.asObject());
            return object == nullptr ? 0 : object->hashCode();
        }
        case ValueType::ARRAY: {
            // 数组用身份哈希，与 java.lang.Object 默认实现一致。
            const auto* object = static_cast<const JavaObject*>(value.asObject());
            if (object == nullptr) return 0;
            const auto identity = reinterpret_cast<uintptr_t>(object);
            return static_cast<int32_t>(identity ^ (identity >> 32));
        }
        case ValueType::STRING: {
            // 与 java.lang.String.hashCode 一致：h = 31*h + s[i]，按有符号 char 累加。
            int32_t hash = 0;
            for (const char ch : value.asString()) hash = 31 * hash + ch;
            return hash;
        }
        case ValueType::BOOLEAN: return value.asBool() ? 1231 : 1237;
        case ValueType::LONG: {
            const int64_t raw = value.asLong();
            return static_cast<int32_t>(raw ^ (raw >> 32));
        }
        case ValueType::FLOAT: {
            const float raw = value.asFloat();
            return static_cast<int32_t>(raw == 0.0f ? 0.0f : raw);   // +0.0/-0.0 同哈希
        }
        case ValueType::DOUBLE: {
            const double raw = value.asDouble();
            const int64_t bits = static_cast<int64_t>(raw == 0.0 ? 0.0 : raw);
            return static_cast<int32_t>(bits ^ (bits >> 32));
        }
        default: return value.asInt();
    }
}

// 子类加载器对应的 DexBundle；非加载器对象返回 nullptr，调用方回退到主 bundle。
const DexBundle* childLoaderBundle(JavaObject* loader) {
    if (loader == nullptr) return nullptr;
    const auto& field = loader->getField("bundle");
    return static_cast<const DexBundle*>(field.asObject());
}

bool readChildLoaderResource(JavaObject& loader, const std::string& name, std::vector<uint8_t>& bytes) {
    const auto* bundle = childLoaderBundle(&loader);
    if (bundle == nullptr) return false;
    return bundle->readResource(name, bytes);
}

bool drainByteArrayInputStream(JavaObject* stream, std::string& body) {
    if (stream == nullptr || stream->class_name != kByteArrayInputStream) return false;
    if (auto* buffered = dynamic_cast<BufferedInputStream*>(stream)) {
        body = std::move(buffered->bytes);
        body.erase(0, buffered->position);
        buffered->bytes.clear();
        buffered->position = 0;
        return true;
    }
    const JavaArray* buffer = streamBuffer(stream);
    if (buffer == nullptr) return false;
    const int64_t pos = stream->getField("pos").asLong();
    const int64_t count = stream->getField("count").asLong();
    body.clear();
    if (pos < count) {
        body.reserve(static_cast<size_t>(count - pos));
        for (int64_t index = pos; index < count; ++index) {
            body.push_back(static_cast<char>(buffer->get(static_cast<size_t>(index)).asInt() & 0xff));
        }
        stream->setField("pos", Value::makeLong(count));
    }
    return true;
}

int readByteArrayInputStream(JavaObject* stream) {
    if (stream == nullptr || stream->class_name != kByteArrayInputStream) return -1;
    if (auto* buffered = dynamic_cast<BufferedInputStream*>(stream)) {
        if (buffered->position == buffered->bytes.size()) return -1;
        return static_cast<unsigned char>(buffered->bytes[buffered->position++]);
    }
    const JavaArray* buffer = streamBuffer(stream);
    const int64_t pos = stream->getField("pos").asLong();
    if (buffer == nullptr || pos >= stream->getField("count").asLong()) return -1;
    stream->setField("pos", Value::makeLong(pos + 1));
    return buffer->get(static_cast<size_t>(pos)).asInt() & 0xff;
}

// 剩余可读字节数（InputStream.available 的语义上限）。
int availableByteArrayInputStream(JavaObject* stream) {
    if (stream == nullptr || stream->class_name != kByteArrayInputStream) return 0;
    if (auto* buffered = dynamic_cast<BufferedInputStream*>(stream)) {
        return buffered->position >= buffered->bytes.size()
                   ? 0
                   : static_cast<int>(buffered->bytes.size() - buffered->position);
    }
    const int64_t pos = stream->getField("pos").asLong();
    const int64_t count = stream->getField("count").asLong();
    return count <= pos ? 0 : static_cast<int>(count - pos);
}

void registerObjectBuiltins(BuiltinRegistry& registry) {
    const std::string kObject = "Ljava/lang/Object;";
    const std::string kSystem = "Ljava/lang/System;";
    const std::string kMath = "Ljava/lang/Math;";
    const std::string kInteger = "Ljava/lang/Integer;";
    const std::string kLong = "Ljava/lang/Long;";
    const std::string kDouble = "Ljava/lang/Double;";
    const std::string kFloat = "Ljava/lang/Float;";
    const std::string kBooleanClass = "Ljava/lang/Boolean;";
    const std::string kCharacter = "Ljava/lang/Character;";
    const std::string kClass = "Ljava/lang/Class;";
    // java.lang.reflect.Modifier 的完整判定集。原先只注册了 isStatic/isAbstract，
    // 导致 Modifier.isInterface 等落到「未实现的内置方法」并返回默认值 false，
    // 反射式 Spider（csp_Bili 等）判断接口/可见性时走错分支。
    for (const auto& [name, bit] : {
             std::pair{"isPublic", 0x0001},    std::pair{"isPrivate", 0x0002},
             std::pair{"isProtected", 0x0004}, std::pair{"isStatic", 0x0008},
             std::pair{"isFinal", 0x0010},     std::pair{"isSynchronized", 0x0020},
             std::pair{"isVolatile", 0x0040},  std::pair{"isTransient", 0x0080},
             std::pair{"isNative", 0x0100},    std::pair{"isInterface", 0x0200},
             std::pair{"isAbstract", 0x0400},  std::pair{"isStrict", 0x0800}}) {
        registry.registerMethod(std::string("Ljava/lang/reflect/Modifier;->") + name + "(I)Z",
            [bit = bit](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeBool((arg(args, 0).asInt() & bit) != 0);
            });
    }
    registry.registerMethod("Ljava/util/Objects;->equals(Ljava/lang/Object;Ljava/lang/Object;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& left = arg(args, 0);
            const auto& right = arg(args, 1);
            const auto null_ref = [](const Value& value) {
                return value.isNull() || value.type == ValueType::VOID ||
                       (value.type == ValueType::INT && value.asInt() == 0);
            };
            if (null_ref(left)) return Value::makeBool(null_ref(right));
            if (left.asObject() && left.asObject() == right.asObject()) return Value::makeBool(true);
            Value result;
            if (left.type == ValueType::OBJECT && host.callObjectOverride("equals", "(Ljava/lang/Object;)Z", args, result))
                return result;
            return Value::makeBool(!null_ref(right) && javaObjectEquals(host, left, right));
        });
    const auto require_non_null = [](InterpreterHost& host, const std::vector<Value>& args,
                                      const std::string&, const std::string&) {
        const auto& value = arg(args, 0);
        if (value.isNull() || value.type == ValueType::VOID ||
            (value.type == ValueType::INT && value.asInt() == 0)) {
            host.throwException("Ljava/lang/NullPointerException;", javaStringOf(arg(args, 1)));
            return Value();
        }
        return value;
    };
    registry.registerMethod("Ljava/util/Objects;->requireNonNull(Ljava/lang/Object;)Ljava/lang/Object;",
                            require_non_null);
    registry.registerMethod("Ljava/util/Objects;->requireNonNull(Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/Object;",
                            require_non_null);
    const std::string kByteStream = "Ljava/io/ByteArrayOutputStream;";
    const std::string kAtomicBoolean = "Ljava/util/concurrent/atomic/AtomicBoolean;";
    const std::string atomic_integer = "Ljava/util/concurrent/atomic/AtomicInteger;";
    const std::string atomic_long = "Ljava/util/concurrent/atomic/AtomicLong;";
    const auto init_atomic_integer = [](InterpreterHost&, const std::vector<Value>& args,
                                        const std::string&, const std::string&) {
        object(args[0])->setField("value", Value::makeInt(arg(args, 1).asInt()));
        return Value();
    };
    registry.registerMethod(atomic_integer + "-><init>()V", init_atomic_integer);
    registry.registerMethod(atomic_integer + "-><init>(I)V", init_atomic_integer);
    registry.registerMethod(atomic_integer + "->get()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeInt(object(args[0])->getField("value").asInt());
        });
    registry.registerMethod(atomic_integer + "->incrementAndGet()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto next = static_cast<uint32_t>(self->getField("value").asInt()) + uint32_t{1};
            const auto value = Value::makeInt(static_cast<int32_t>(next));
            self->setField("value", value);
            return value;
        });
    registry.registerMethod(atomic_integer + "->getAndIncrement()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asInt();
            self->setField("value", Value::makeInt(static_cast<int32_t>(
                static_cast<uint32_t>(previous) + uint32_t{1})));
            return Value::makeInt(previous);
        });
    registry.registerMethod(atomic_integer + "->set(I)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_integer + "->getAndSet(I)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asInt();
            self->setField("value", arg(args, 1));
            return Value::makeInt(previous);
        });

    // AtomicLong：必须用 64 位无符号做加法才能得到 Java 的溢出回绕语义
    // （Long.MAX_VALUE + 1 -> Long.MIN_VALUE），用有符号加法是未定义行为。
    registry.registerMethod(atomic_long + "-><init>()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", Value::makeLong(0));
            return Value();
        });
    registry.registerMethod(atomic_long + "-><init>(J)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", Value::makeLong(arg(args, 1).asLong()));
            return Value();
        });
    registry.registerMethod(atomic_long + "->get()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeLong(object(args[0])->getField("value").asLong());
        });
    registry.registerMethod(atomic_long + "->incrementAndGet()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto next = static_cast<uint64_t>(self->getField("value").asLong()) + uint64_t{1};
            const auto value = Value::makeLong(static_cast<int64_t>(next));
            self->setField("value", value);
            return value;
        });
    registry.registerMethod(atomic_long + "->getAndIncrement()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asLong();
            self->setField("value", Value::makeLong(static_cast<int64_t>(
                static_cast<uint64_t>(previous) + uint64_t{1})));
            return Value::makeLong(previous);
        });
    registry.registerMethod(atomic_long + "->decrementAndGet()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto next = static_cast<uint64_t>(self->getField("value").asLong()) - uint64_t{1};
            const auto value = Value::makeLong(static_cast<int64_t>(next));
            self->setField("value", value);
            return value;
        });
    registry.registerMethod(atomic_long + "->getAndDecrement()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asLong();
            self->setField("value", Value::makeLong(static_cast<int64_t>(
                static_cast<uint64_t>(previous) - uint64_t{1})));
            return Value::makeLong(previous);
        });
    registry.registerMethod(atomic_long + "->set(J)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_long + "->getAndSet(J)J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asLong();
            self->setField("value", arg(args, 1));
            return Value::makeLong(previous);
        });
    registry.registerMethod(atomic_long + "->compareAndSet(JJ)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            if (self->getField("value").asLong() != arg(args, 1).asLong()) return Value::makeBool(false);
            self->setField("value", arg(args, 2));
            return Value::makeBool(true);
        });
    registry.registerMethod(atomic_long + "->addAndGet(J)J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto next = static_cast<uint64_t>(self->getField("value").asLong()) +
                              static_cast<uint64_t>(arg(args, 1).asLong());
            const auto value = Value::makeLong(static_cast<int64_t>(next));
            self->setField("value", value);
            return value;
        });
    registry.registerMethod(atomic_long + "->getAndAdd(J)J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value").asLong();
            self->setField("value", Value::makeLong(static_cast<int64_t>(
                static_cast<uint64_t>(previous) + static_cast<uint64_t>(arg(args, 1).asLong()))));
            return Value::makeLong(previous);
        });

    // AtomicBoolean：(Z) 构造 / get / set / getAndSet / compareAndSet / lazySet
    const std::string atomic_bool = "Ljava/util/concurrent/atomic/AtomicBoolean;";
    for (const auto* sig : {"()V", "(Z)V"}) {
        const bool with_arg = std::string(sig) == "(Z)V";
        registry.registerMethod(atomic_bool + "-><init>" + sig,
            [with_arg](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                self->setField("value", Value::makeBool(with_arg ? arg(args, 1).asBool() : false));
                return Value();
            });
    }
    registry.registerMethod(atomic_bool + "->get()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(object(args[0])->getField("value").asBool());
        });
    registry.registerMethod(atomic_bool + "->set(Z)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_bool + "->lazySet(Z)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_bool + "->getAndSet(Z)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const bool previous = self->getField("value").asBool();
            self->setField("value", arg(args, 1));
            return Value::makeBool(previous);
        });
    registry.registerMethod(atomic_bool + "->compareAndSet(ZZ)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            if (self->getField("value").asBool() != arg(args, 1).asBool()) return Value::makeBool(false);
            self->setField("value", arg(args, 2));
            return Value::makeBool(true);
        });

    registry.registerMethod("Ljava/lang/ref/WeakReference;-><init>(Ljava/lang/Object;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto target = arg(args, 1);
            object(args[0])->setField(JavaObject::kWeakReferent, target.isReference() ? target : Value::makeObject(nullptr));
            return Value();
        });
    for (const std::string owner : {"Ljava/lang/ref/Reference;", "Ljava/lang/ref/WeakReference;"}) {
        registry.registerMethod(owner + "->get()Ljava/lang/Object;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto target = object(args[0])->getField(JavaObject::kWeakReferent);
                return target.isReference() ? target : Value::makeObject(nullptr);
            });
        registry.registerMethod(owner + "->clear()V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                object(args[0])->setField(JavaObject::kWeakReferent, Value::makeObject(nullptr));
                return Value();
            });
    }

    // AtomicReference：按值比较（探针要求 "same text" 的两个不同 String 对象 CAS 成功）。
    const std::string atomic_ref = "Ljava/util/concurrent/atomic/AtomicReference;";
    for (const auto* sig : {"()V", "(Ljava/lang/Object;)V"}) {
        const bool with_arg = std::string(sig) != "()V";
        registry.registerMethod(atomic_ref + "-><init>" + sig,
            [with_arg](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = object(args[0]);
                self->setField("value", with_arg ? arg(args, 1) : Value::makeObject(nullptr));
                return Value();
            });
    }
    registry.registerMethod(atomic_ref + "->get()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("value");
        });
    registry.registerMethod(atomic_ref + "->set(Ljava/lang/Object;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_ref + "->lazySet(Ljava/lang/Object;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("value", arg(args, 1));
            return Value();
        });
    registry.registerMethod(atomic_ref + "->getAndSet(Ljava/lang/Object;)Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto previous = self->getField("value");
            self->setField("value", arg(args, 1));
            return previous;
        });
    registry.registerMethod(atomic_ref + "->compareAndSet(Ljava/lang/Object;Ljava/lang/Object;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto current = self->getField("value");
            const auto& expected = arg(args, 1);
            const bool same = javaObjectEquals(host, current, expected);
            if (!same) return Value::makeBool(false);
            self->setField("value", arg(args, 2));
            return Value::makeBool(true);
        });
    const std::string kFileInput = kFileInputStream;
    const std::string kInputReader = kInputStreamReader;
    const std::string kBuffered = kBufferedReader;
    registry.registerMethod(kClass + "->forName(Ljava/lang/String;)Ljava/lang/Class;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto name = javaStringOf(arg(args, 0));
            if (name.empty()) {
                host.throwException("Ljava/lang/ClassNotFoundException;", "empty class name");
                return Value();
            }
            if (name.front() != '[') {
                std::replace(name.begin(), name.end(), '.', '/');
                name = "L" + name + ";";
            }
            return host.classObject(name);
        });

    registry.registerMethod("Ljava/util/Date;-><init>()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto now = std::chrono::system_clock::now().time_since_epoch();
            const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
            static_cast<JavaObject*>(arg(args, 0).asObject())->setField("time", Value::makeLong(millis));
            return Value();
        });
    const auto setTime = [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
        static_cast<JavaObject*>(arg(args, 0).asObject())->setField("time", Value::makeLong(arg(args, 1).asLong()));
        return Value();
    };
    registry.registerMethod("Ljava/util/Date;-><init>(J)V", setTime);
    registry.registerMethod("Ljava/util/Date;->setTime(J)V", setTime);
    registry.registerMethod("Ljava/util/Date;->getTime()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return static_cast<JavaObject*>(arg(args, 0).asObject())->getField("time");
        });
    const std::string kCalendar = "Ljava/util/Calendar;";
    const auto newCalendar = [](InterpreterHost& host, const std::string& type) {
        auto* calendar = host.newObject(type);
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        calendar->setField("timeInMillis", Value::makeLong(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count()));
        return Value::makeObject(calendar);
    };
    registry.registerMethod(kCalendar + "->getInstance()Ljava/util/Calendar;",
        [newCalendar](InterpreterHost& host, const std::vector<Value>&, const std::string& type, const std::string&) {
            return newCalendar(host, type);
        });
    registry.registerMethod(kCalendar + "->getInstance(Ljava/util/TimeZone;Ljava/util/Locale;)Ljava/util/Calendar;",
        [newCalendar](InterpreterHost& host, const std::vector<Value>&, const std::string& type, const std::string&) {
            return newCalendar(host, type);
        });
    registry.registerMethod(kCalendar + "->getTimeInMillis()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("timeInMillis");
        });
    registry.registerMethod(kCalendar + "->setTimeInMillis(J)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(args[0])->setField("timeInMillis", Value::makeLong(arg(args, 1).asLong()));
            return Value();
        });
    registry.registerMethod(kCalendar + "->get(I)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* calendar = object(args[0]);
            const auto millis = calendar->getField("timeInMillis").asLong();
            const int remainder = static_cast<int>((millis % 1000 + 1000) % 1000);
            return Value::makeInt(calendarField(calendarTime(*calendar), remainder, arg(args, 1).asInt()));
        });
    registry.registerMethod(kCalendar + "->set(II)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* calendar = object(args[0]);
            const auto millis = calendar->getField("timeInMillis").asLong();
            int remainder = static_cast<int>((millis % 1000 + 1000) % 1000);
            auto value = calendarTime(*calendar);
            setCalendarField(value, remainder, arg(args, 1).asInt(), arg(args, 2).asInt());
            calendar->setField("timeInMillis", Value::makeLong(calendarMillis(value, remainder)));
            return Value();
        });
    registry.registerMethod(kCalendar + "->set(IIIIII)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* calendar = object(args[0]);
            std::tm value{};
            value.tm_year = arg(args, 1).asInt() - 1900;
            value.tm_mon = arg(args, 2).asInt();
            value.tm_mday = arg(args, 3).asInt();
            value.tm_hour = arg(args, 4).asInt();
            value.tm_min = arg(args, 5).asInt();
            value.tm_sec = arg(args, 6).asInt();
            value.tm_isdst = -1;
            calendar->setField("timeInMillis", Value::makeLong(calendarMillis(value, 0)));
            return Value();
        });
    registry.registerMethod(kCalendar + "->getTime()Ljava/util/Date;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* date = host.newObject("Ljava/util/Date;");
            date->setField("time", object(args[0])->getField("timeInMillis"));
            return Value::makeObject(date);
        });
    registry.registerMethod(kCalendar + "->setTime(Ljava/util/Date;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* date = object(args[1]);
            if (!date) {
                host.throwException("Ljava/lang/NullPointerException;", "Calendar date");
                return Value();
            }
            object(args[0])->setField("timeInMillis", date->getField("time"));
            return Value();
        });

    const std::string kLocale = "Ljava/util/Locale;";
    const auto defaultLocale = [](InterpreterHost& host, const std::vector<Value>&,
                                  const std::string&, const std::string&) {
        auto* locale = host.newObject("Ljava/util/Locale;");
        if (locale == nullptr) return Value();
        setLocaleFields(*locale, defaultLocaleTag());
        return Value::makeObject(locale);
    };
    registry.registerMethod(kLocale + "->getDefault()Ljava/util/Locale;", defaultLocale);
    registry.registerMethod(kLocale + "->getDefault(Ljava/util/Locale$Category;)Ljava/util/Locale;",
                            defaultLocale);
    static constexpr std::pair<const char*, const char*> localeGetters[] = {
        {"getLanguage", "language"}, {"getCountry", "country"}, {"getVariant", "variant"},
        {"toLanguageTag", "languageTag"}, {"toString", "toString"}
    };
    for (const auto& getter : localeGetters) {
        registry.registerMethod(kLocale + "->" + getter.first + "()Ljava/lang/String;",
            [field = getter.second](InterpreterHost&, const std::vector<Value>& args,
                                    const std::string&, const std::string&) {
                auto* locale = object(arg(args, 0));
                if (locale == nullptr) return Value::makeString("");
                return locale->getField(field);
            });
    }

    const std::string kLogger = "Ljava/util/logging/Logger;";
    registry.registerMethod(kLogger + "->getLogger(Ljava/lang/String;)Ljava/util/logging/Logger;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string& type, const std::string&) {
            auto* logger = host.newObject(type);
            if (logger) {
                logger->setField("name", arg(args, 0));
                logger->setField("effectiveLevel", Value::makeInt(800));
            }
            return Value::makeObject(logger);
        });
    registry.registerMethod(kLogger + "->getName()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(args[0])->getField("name");
        });
    registry.registerMethod(kLogger + "->isLoggable(Ljava/util/logging/Level;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* logger = object(arg(args, 0));
            auto* level = object(arg(args, 1));
            if (!level) {
                host.throwException("Ljava/lang/NullPointerException;", "Logger level");
                return Value();
            }
            return Value::makeBool(level->getField("value").asInt() >=
                                   logger->getField("effectiveLevel").asInt());
        });
    registry.registerMethod(kLogger + "->setLevel(Ljava/util/logging/Level;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* logger = object(arg(args, 0));
            auto* level = object(arg(args, 1));
            logger->setField("effectiveLevel", Value::makeInt(
                level ? level->getField("value").asInt() : 800));
            return Value();
        });
    for (const char* method : {"log", "info", "warning", "fine", "finer",
                               "finest", "severe", "config", "entering", "exiting"}) {
        registry.registerMethod(kLogger, method,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value();
            });
    }
    for (const auto* signature : {"(Ljava/lang/String;)V", "(Ljava/lang/String;Ljava/util/Locale;)V"}) {
        registry.registerMethod(std::string("Ljava/text/SimpleDateFormat;-><init>") + signature,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                if (arg(args, 1).isNull()) {
                    host.throwException("Ljava/lang/NullPointerException;", "SimpleDateFormat pattern");
                    return Value();
                }
                static_cast<JavaObject*>(arg(args, 0).asObject())->setField("pattern", arg(args, 1));
                return Value();
            });
    }
    for (const auto* owner : {"Ljava/text/DateFormat;", "Ljava/text/SimpleDateFormat;"}) {
        registry.registerMethod(std::string(owner) + "->format(Ljava/util/Date;)Ljava/lang/String;", formatDate);
    }

    const auto storeBoolean = [](InterpreterHost&, const std::vector<Value>& args,
                                 const std::string&, const std::string&) {
        auto* receiver = static_cast<JavaObject*>(arg(args, 0).asObject());
        receiver->setField("value", Value::makeBool(arg(args, 1).asBool()));
        return Value();
    };
    // Native builtins run with the interpreter's execution lock held.
    registry.registerMethod(kAtomicBoolean, "<init>", storeBoolean);
    registry.registerMethod(kAtomicBoolean + "->set(Z)V", storeBoolean);
    registry.registerMethod(kAtomicBoolean + "->get()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* receiver = static_cast<JavaObject*>(arg(args, 0).asObject());
            return Value::makeBool(receiver->getField("value").asBool());
        });
    registry.registerMethod(kAtomicBoolean + "->compareAndSet(ZZ)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* receiver = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (receiver->getField("value").asBool() != arg(args, 1).asBool()) return Value::makeBool(false);
            receiver->setField("value", Value::makeBool(arg(args, 2).asBool()));
            return Value::makeBool(true);
        });

    registry.registerMethod(std::string(kStringReader) + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* reader = dynamic_cast<StringReader*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            const auto& source = arg(args, 1);
            if (source.isNull() || source.type == ValueType::INT) {
                host.throwException("Ljava/lang/NullPointerException;", "StringReader input");
            } else if (reader != nullptr) {
                reader->data = str::utf8ToUtf16(javaStringOf(source));
            }
            return Value();
        });
    registry.registerMethod(kStringReader, "markSupported",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(true);
        });
    const auto readerOperation = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string& operation) {
        auto* reader = dynamic_cast<StringReader*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (reader == nullptr) return Value();
        if (operation == "close") {
            reader->closed = true;
            reader->data.clear();
            return Value();
        }
        if (reader->closed) {
            host.throwException("Ljava/io/IOException;", "Reader is closed");
            return Value();
        }
        if (operation == "mark") {
            if (arg(args, 1).asInt() < 0) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Reader read-ahead limit");
                return Value();
            }
            reader->mark = reader->position;
            return Value();
        }
        if (operation == "reset") {
            reader->position = reader->mark;
            return Value();
        }
        const size_t remaining = reader->data.size() - reader->position;
        if (operation == "skip") {
            const auto offset = std::clamp(arg(args, 1).asLong(),
                                          -static_cast<int64_t>(reader->position), static_cast<int64_t>(remaining));
            reader->position = static_cast<size_t>(static_cast<int64_t>(reader->position) + offset);
            return Value::makeLong(offset);
        }
        if (args.size() == 1) return Value::makeInt(remaining ? reader->data[reader->position++] : -1);
        auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (array == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "Reader output buffer");
            return Value();
        }
        const auto offset = static_cast<size_t>(arg(args, 2).asInt());
        const auto requested = args.size() == 2 ? array->length() : static_cast<size_t>(arg(args, 3).asInt());
        if (offset > array->length() || requested > array->length() - offset) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Reader output buffer");
            return Value();
        }
        if (requested == 0) return Value::makeInt(0);
        if (remaining == 0) return Value::makeInt(-1);
        const auto count = std::min(requested, remaining);
        for (size_t i = 0; i < count; ++i) array->set(offset + i, Value::makeInt(reader->data[reader->position++]));
        return Value::makeInt(static_cast<int32_t>(count));
    };
    for (const char* operation : {"mark", "reset", "skip", "read", "close"}) {
        registry.registerMethod(kStringReader, operation, readerOperation);
    }

    const std::string charset = "Ljava/nio/charset/Charset;";
    registry.registerMethod(charset + "->defaultCharset()" + charset,
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.defaultCharset();
        });
    registry.registerMethod(charset + "->forName(Ljava/lang/String;)Ljava/nio/charset/Charset;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string& type, const std::string&) {
            const auto name = str::toLower(javaStringOf(arg(args, 0)));
            const std::pair<const char*, const char*> supported[] = {
                {"utf-8", "UTF-8"}, {"utf8", "UTF-8"}, {"us-ascii", "US-ASCII"}, {"ascii", "US-ASCII"},
                {"iso-8859-1", "ISO-8859-1"}, {"latin1", "ISO-8859-1"}, {"utf-16", "UTF-16"},
                {"utf-16le", "UTF-16LE"}, {"utf-16be", "UTF-16BE"}, {"gbk", "GBK"}, {"gb2312", "GB2312"}
            };
            for (const auto& [alias, canonical] : supported) {
                if (name != alias) continue;
                auto* object = host.newObject(type);
                object->setField("name", Value::makeString(canonical));
                return Value::makeObject(object);
            }
            host.throwException("Ljava/nio/charset/UnsupportedCharsetException;", "Charset.forName");
            return Value();
        });
    for (const char* method : {"name", "toString"}) {
        registry.registerMethod(charset, method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return static_cast<JavaObject*>(arg(args, 0).asObject())->getField("name");
            });
    }
    const std::string encoder = "Ljava/nio/charset/CharsetEncoder;";
    registry.registerMethod(charset + "->newEncoder()" + encoder,
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* instance = host.newObject("Ljava/nio/charset/CharsetEncoder;");
            if (!instance) {
                host.throwException("Ljava/lang/OutOfMemoryError;", "Charset.newEncoder");
                return Value();
            }
            instance->setField("charset", arg(args, 0));
            return Value::makeObject(instance);
        });
    registry.registerMethod(encoder + "->charset()" + charset,
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("charset");
        });
    registry.registerMethod(encoder + "->canEncode(C)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* encoding = object(object(arg(args, 0))->getField("charset"));
            const auto unit = static_cast<char16_t>(arg(args, 1).asInt());
            return Value::makeBool(canEncodeText(std::u16string(1, unit), javaStringOf(encoding->getField("name"))));
        });
    registry.registerMethod(encoder + "->canEncode(Ljava/lang/CharSequence;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& input = arg(args, 1);
            if (input.isNull() || input.type == ValueType::VOID ||
                (input.type == ValueType::INT && input.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "CharsetEncoder.canEncode");
                return Value();
            }
            const auto* encoding = object(object(arg(args, 0))->getField("charset"));
            return Value::makeBool(canEncodeText(str::utf8ToUtf16(javaStringOf(input)),
                                                  javaStringOf(encoding->getField("name"))));
        });

    registry.registerMethod("Ljava/lang/reflect/Array;->getLength(Ljava/lang/Object;)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& input = arg(args, 0);
            if (auto* array = dynamic_cast<JavaArray*>(object(input))) return Value::makeInt(static_cast<int32_t>(array->length()));
            const bool missing = input.isNull() || (input.type == ValueType::INT && !input.asInt());
            host.throwException(missing ? "Ljava/lang/NullPointerException;" : "Ljava/lang/IllegalArgumentException;",
                                "Expected array");
            return Value();
        });
    registry.registerMethod("Ljava/lang/Enum;->equals(Ljava/lang/Object;)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(object(args[0]) == object(args[1]));
        });
    registry.registerMethod("Ljava/lang/Enum;-><init>(Ljava/lang/String;I)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            self->setField("java.lang.Enum.name", arg(args, 1));
            self->setField("java.lang.Enum.ordinal", arg(args, 2));
            return Value();
        });
    for (const char* method : {"name", "ordinal", "toString"}) {
        registry.registerMethod("Ljava/lang/Enum;", method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& method) {
                const auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
                return self->getField(method == "ordinal" ? "java.lang.Enum.ordinal" : "java.lang.Enum.name");
            });
    }
    const auto setUuid = [](JavaObject& uuid, const std::string& bytes) {
        auto digits = crypto::toHex(bytes);
        for (size_t index : {20u, 16u, 12u, 8u}) digits.insert(index, 1, '-');
        uuid.setField("uuid", Value::makeString(digits));
    };
    registry.registerMethod("Ljava/util/UUID;-><init>(JJ)V",
        [setUuid](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            std::string bytes;
            bytes.reserve(16);
            for (size_t index : {1u, 2u}) {
                const auto bits = static_cast<uint64_t>(args[index].asLong());
                for (int shift = 56; shift >= 0; shift -= 8) {
                    bytes.push_back(static_cast<char>((bits >> shift) & 0xff));
                }
            }
            setUuid(*object(args[0]), bytes);
            return Value();
        });
    registry.registerMethod("Ljava/util/UUID;->randomUUID()Ljava/util/UUID;",
        [setUuid](InterpreterHost& host, const std::vector<Value>&, const std::string& type, const std::string&) {
            std::random_device entropy;
            std::string bytes(16, '\0');
            for (char& byte : bytes) byte = static_cast<char>(entropy() & 255);
            bytes[6] = static_cast<char>((bytes[6] & 15) | 0x40);
            bytes[8] = static_cast<char>((bytes[8] & 63) | 0x80);
            auto* uuid = host.newObject(type);
            setUuid(*uuid, bytes);
            return Value::makeObject(uuid);
        });
    registry.registerMethod("Ljava/util/UUID;->toString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return static_cast<JavaObject*>(arg(args, 0).asObject())->getField("uuid");
        });
    registry.registerMethod("Ljava/lang/Boolean;->booleanValue()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(boxedNumber(arg(args, 0)).asBool());
        });
    // ---- java.io.Writer 家族（FileWriter / BufferedWriter / OutputStreamWriter）----
    // receiver 是 host.newObject 造出的普通 JavaObject，所以状态统一存进 fields：
    //   path    目标文件（FileWriter）
    //   append  追加模式
    //   pending 尚未 flush 的 UTF-8 字节
    //   sink    下游 writer 对象（BufferedWriter 包裹时）
    //   closed  是否已关闭
    const auto writerPending = [](JavaObject* writer) {
        return writer == nullptr ? std::string() : javaStringOf(writer->getField("pending"));
    };
    const auto writerSink = [](JavaObject* writer) {
        return writer == nullptr ? nullptr : object(writer->getField("sink"));
    };
    const auto writeThrough = [writerPending](InterpreterHost& host, JavaObject* writer, const std::string& bytes) {
        if (writer == nullptr) return;
        if (writer->getField("closed").asBool()) {
            host.throwException("Ljava/io/IOException;", "Writer is closed");
            return;
        }
        writer->setField("pending", Value::makeString(writerPending(writer) + bytes));
    };

    // 按 Writer 的 charset 把 UTF-16 code unit 编码成字节。
    // UTF-16LE/BE：逐 code unit 直转，落单代理项原样输出（Java 的 CharsetEncoder
    // 在 REPLACE 模式下对本测试用到的编码就是保留原 unit）。
    // 其余（UTF-8 / GBK 等）：走既有 UTF-8 编码器。
    const auto encodeWriterText = [](JavaObject* writer, const std::u16string& units) {
        std::string encoding = "UTF-8";
        for (JavaObject* w = writer; w != nullptr;) {
            const auto name = javaStringOf(w->getField("encoding"));
            if (!name.empty()) { encoding = name; break; }
            JavaObject* next = nullptr;
            for (const char* field : {"target", "sink", "out", "writer"}) {
                if (auto* candidate = object(w->getField(field))) { next = candidate; break; }
            }
            w = next;
        }
        std::string upper;
        for (char ch : encoding) upper.push_back(static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch));
        const bool little = upper.find("UTF-16LE") != std::string::npos;
        const bool big = upper.find("UTF-16BE") != std::string::npos;
        // 无后缀的 "UTF-16" 在 Java 里默认大端并写 BOM（FF FE / FE FF）。
        const bool bom_utf16 = !little && !big && upper.find("UTF-16") != std::string::npos;
        if (!little && !big && !bom_utf16) return str::utf16ToUtf8(units);
        const bool use_little = little;
        std::string out;
        out.reserve(units.size() * 2 + 2);
        // BOM 只在流的最开头写一次。此前每次 write 都补一遍，导致
        // "fe ff ... fe ff ..." 这样重复的 BOM，落盘字节整体错位。
        if (bom_utf16 && writer != nullptr && !writer->getField("bomWritten").asBool()) {
            out.push_back(static_cast<char>(0xfe));
            out.push_back(static_cast<char>(0xff));
            writer->setField("bomWritten", Value::makeBool(true));
        }
        for (const char16_t unit : units) {
            const auto value = static_cast<uint16_t>(unit);
            const auto lo = static_cast<char>(value & 0xff);
            const auto hi = static_cast<char>((value >> 8) & 0xff);
            if (use_little) { out.push_back(lo); out.push_back(hi); }
            else { out.push_back(hi); out.push_back(lo); }
        }
        return out;
    };

    // Propagate flush/close even with an empty buffer. In particular an
    // encoder error during close must not leave a shared descriptor valid.
    const auto commitWriter = [writerPending, writerSink](InterpreterHost& host, JavaObject* writer,
                                                          bool closing) {
        if (!writer) return;
        if (writer->getField("closed").asBool()) {
            if (!closing) host.throwException("Ljava/io/IOException;", "Writer is closed");
            return;
        }
        if (closing) writer->setField("closed", Value::makeBool(true));
        const bool malformed = closing && writer->getField("pendingHighSurrogate").asInt() != 0;
        const auto buffered = writerPending(writer);
        if (auto* sink = writerSink(writer)) {
            const auto& name = sink->class_name;
            if (name == kBufferedWriter || name == kFileWriter || name == kOutputStreamWriter) {
                sink->setField("pending", Value::makeString(writerPending(sink) + buffered));
            } else if (!buffered.empty()) {
                auto* array = host.newArray(ValueType::BYTE, buffered.size());
                for (size_t i = 0; i < buffered.size(); ++i)
                    array->set(i, Value::makeInt(static_cast<int8_t>(buffered[i])));
                host.callMethod(name, "write", "([BII)V",
                                {Value::makeObject(sink), Value::makeArray(array),
                                 Value::makeInt(0), Value::makeInt(static_cast<int32_t>(buffered.size()))});
                if (host.callFailed()) return;
            }
            writer->setField("pending", Value::makeString(""));
            host.callMethod(name, closing ? "close" : "flush", "()V", {Value::makeObject(sink)});
        } else {
            const auto path = javaStringOf(writer->getField("path"));
            if (!path.empty() && (!buffered.empty() || !writer->getField("append").asBool())) {
                std::string content;
                if (writer->getField("append").asBool() && fsutil::exists(path) && !fsutil::readFile(path, content)) {
                    host.throwException("Ljava/io/IOException;", "Unable to read output file");
                    return;
                }
                if (!fsutil::writeFile(path, content + buffered)) {
                    host.throwException("Ljava/io/IOException;", "Unable to write output file");
                    return;
                }
                writer->setField("pending", Value::makeString(""));
                writer->setField("append", Value::makeBool(true));
            }
        }
        if (malformed && !host.callFailed())
            host.throwException("Ljava/nio/charset/MalformedInputException;", "unpaired high surrogate");
    };

    registry.registerMethod("Ljava/io/FileWriter;-><init>(Ljava/io/FileDescriptor;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* writer = object(arg(args, 0));
            auto* sink = host.heap().create<JavaFileOutputStream>();
            host.callMethod(kFileOutputStream, "<init>", "(Ljava/io/FileDescriptor;)V",
                            {Value::makeObject(sink), arg(args, 1)});
            if (!host.callFailed() && writer) {
                writer->setField("sink", Value::makeObject(sink));
                writer->setField("encoding", Value::makeString("UTF-8"));
                writer->setField("pending", Value::makeString(""));
                writer->setField("closed", Value::makeBool(false));
            }
            return Value();
        });

    // FileWriter <init>：(File;Z) / (File;) / (String;) / (String;Z) / (File;Charset;Z)
    for (const auto* signature : {"(Ljava/io/File;Z)V", "(Ljava/io/File;)V",
                                  "(Ljava/lang/String;)V", "(Ljava/lang/String;Z)V",
                                  "(Ljava/io/File;Ljava/nio/charset/Charset;Z)V"}) {
        registry.registerMethod(std::string(kFileWriter) + "-><init>" + signature,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&,
               const std::string&) {
                auto* receiver = object(arg(args, 0));
                if (receiver == nullptr) return Value();
                // args[1] 可能是 File 也可能是 String，取路径。
                std::string path;
                if (auto* file = object(arg(args, 1))) {
                    path = javaStringOf(file->getField("path"));
                }
                if (path.empty() && arg(args, 1).type == ValueType::STRING) {
                    path = javaStringOf(arg(args, 1));
                }
                if (path.empty()) {
                    host.throwException("Ljava/io/FileNotFoundException;", "FileWriter path");
                    return Value();
                }
                // 追加标志总是最后一个布尔参数。
                bool append = false;
                for (size_t index = 2; index < args.size(); ++index) {
                    if (arg(args, index).type == ValueType::BOOLEAN) append = arg(args, index).asBool();
                }
                receiver->setField("path", Value::makeString(path));
                receiver->setField("append", Value::makeBool(append));
                receiver->setField("pending", Value::makeString(std::string()));
                receiver->setField("closed", Value::makeBool(false));
                // 记录编码名，供 getEncoding() 回读；FileWriter(File;Charset;Z) 用传入的 Charset。
                std::string encoding = "UTF-8";
                for (size_t index = 2; index < args.size(); ++index) {
                    if (auto* charset = object(arg(args, index))) {
                        const auto name = javaStringOf(charset->getField("name"));
                        if (!name.empty()) encoding = name;
                    }
                }
                receiver->setField("encoding", Value::makeString(encoding));
                return Value();
            });
    }
    // BufferedWriter <init>(Writer;) / <init>(Writer;I)
    for (const auto* signature : {"(Ljava/io/Writer;)V", "(Ljava/io/Writer;I)V"}) {
        registry.registerMethod(std::string(kBufferedWriter) + "-><init>" + signature,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* receiver = object(arg(args, 0));
                if (receiver == nullptr) return Value();
                receiver->setField("sink", arg(args, 1));
                receiver->setField("pending", Value::makeString(std::string()));
                receiver->setField("closed", Value::makeBool(false));
                return Value();
            });
    }
    // OutputStreamWriter <init>(OutputStream;Charset) / (OutputStream;) / (OutputStream;CharsetEncoder)
    for (const auto* signature : {"(Ljava/io/OutputStream;Ljava/nio/charset/Charset;)V",
                                  "(Ljava/io/OutputStream;)V", "(Ljava/io/OutputStream;Ljava/lang/String;)V",
                                  "(Ljava/io/OutputStream;Ljava/nio/charset/CharsetEncoder;)V"}) {
        const bool encoder_form =
            std::string(signature) == "(Ljava/io/OutputStream;Ljava/nio/charset/CharsetEncoder;)V";
        registry.registerMethod(std::string(kOutputStreamWriter) + "-><init>" + signature,
            [encoder_form](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* receiver = object(arg(args, 0));
                if (receiver == nullptr) return Value();
                // 直接持有下游 OutputStream；写入时通过它的 write([BII)V 下推。
                receiver->setField("sink", arg(args, 1));
                receiver->setField("pending", Value::makeString(std::string()));
                receiver->setField("closed", Value::makeBool(false));
                std::string encoding = "UTF-8";
                if (auto* charset = object(arg(args, 2))) {
                    // CharsetEncoder 形态：编码名在 encoder.charset.name，不在 encoder 上。
                    auto* source = charset;
                    if (encoder_form) {
                        if (auto* inner = object(charset->getField("charset"))) source = inner;
                    }
                    const auto name = javaStringOf(source->getField("name"));
                    if (!name.empty()) encoding = name;
                }
                receiver->setField("encoding", Value::makeString(encoding));
                // CharsetEncoder 形态：记录编码器，用于"不可映射字符必须报错"的严格语义。
                if (encoder_form && object(arg(args, 2))) receiver->setField("encoder", arg(args, 2));
                return Value();
            });
    }
    // write(String;II)：按 code unit 切片，再按 OutputStreamWriter 的 charset 编码。
    // 注意 UTF-16LE/BE 必须编码"原始 code unit"，不能先转 UTF-8——否则落单代理项
    // （如单独写 0xD83D 再写 0xDE00）会被 UTF-8 编码器替换成 U+FFFD，字节全错。
    for (const auto* owner : {kBufferedWriter, kOutputStreamWriter, kFileWriter, kWriter}) {
        registry.registerMethod(std::string(owner) + "->write(Ljava/lang/String;)V",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (!writer || arg(args, 1).isNull()) {
                    host.throwException("Ljava/lang/NullPointerException;", "Writer string");
                    return Value();
                }
                writeThrough(host, writer, encodeWriterText(writer, str::utf8ToUtf16(javaStringOf(arg(args, 1)))));
                return Value();
            });
        registry.registerMethod(std::string(owner) + "->write(Ljava/lang/String;II)V",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (writer == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "Writer receiver");
                    return Value();
                }
                const auto units = str::utf8ToUtf16(javaStringOf(arg(args, 1)));
                const int32_t offset = arg(args, 2).asInt();
                const int32_t length = arg(args, 3).asInt();
                if (offset < 0 || length < 0 ||
                    static_cast<size_t>(offset) + static_cast<size_t>(length) > units.size()) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Writer range");
                    return Value();
                }
                const std::u16string slice =
                    units.substr(static_cast<size_t>(offset), static_cast<size_t>(length));
                writeThrough(host, writer, encodeWriterText(writer, slice));
                return Value();
            });
        // write(I)V：单个 code unit。UTF-16 编码下每个 unit 独立成 2 字节，
        // 因此落单代理项必须原样输出（不能等配对，也不能走 UTF-8）。
        registry.registerMethod(std::string(owner) + "->write(I)V",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (writer == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "Writer receiver");
                    return Value();
                }
                std::u16string unit{static_cast<char16_t>(arg(args, 1).asInt())};
                if (object(writer->getField("encoder"))) {
                    const auto high = writer->getField("pendingHighSurrogate").asInt();
                    const bool low = unit[0] >= 0xdc00 && unit[0] <= 0xdfff;
                    if (high) writer->setField("pendingHighSurrogate", Value::makeInt(0));
                    if (low != (high != 0)) {
                        host.throwException("Ljava/nio/charset/MalformedInputException;", "unpaired surrogate");
                        return Value();
                    }
                    if (unit[0] >= 0xd800 && unit[0] <= 0xdbff) {
                        writer->setField("pendingHighSurrogate", Value::makeInt(unit[0]));
                        return Value();
                    }
                    if (high) unit.insert(unit.begin(), static_cast<char16_t>(high));
                    if (!canEncodeText(unit, javaStringOf(writer->getField("encoding")))) {
                        host.throwException("Ljava/nio/charset/UnmappableCharacterException;", "unmappable character");
                        return Value();
                    }
                }
                const auto encoded = encodeWriterText(writer, unit);
                writeThrough(host, writer, encoded);
                return Value();
            });
    }
    // Appendable.append(...)：Writer 家族都要支持，且必须返回 this（链式调用契约）。
    // 注意：调用方常用 callInterfaceMethod("Ljava/lang/Appendable;", ...)，它先按接口名
    // 查 handler、再回退到 receiver 的实际类，因此这里必须对接口名也注册一份。
    for (const auto* owner : {kFileWriter, kBufferedWriter, kOutputStreamWriter, kWriter,
                              "Ljava/lang/Appendable;"}) {
        registry.registerMethod(std::string(owner) + "->append(Ljava/lang/CharSequence;)Ljava/lang/Appendable;",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (!writer) {
                    host.throwException("Ljava/lang/NullPointerException;", "Appendable receiver");
                    return Value();
                }
                const auto& text = arg(args, 1);
                std::u16string units;
                if (!text.isNull()) units = str::utf8ToUtf16(javaStringOf(text));
                writeThrough(host, writer, encodeWriterText(writer, units));
                return Value::makeObject(writer);
            });
        registry.registerMethod(std::string(owner) + "->append(Ljava/lang/CharSequence;II)Ljava/lang/Appendable;",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (!writer) {
                    host.throwException("Ljava/lang/NullPointerException;", "Appendable receiver");
                    return Value();
                }
                const auto& text = arg(args, 1);
                // Java 规范：append((CharSequence)null, start, end) 等价于对字符串 "null" 切片。
                std::u16string units = text.isNull() ? std::u16string(u"null")
                                                     : str::utf8ToUtf16(javaStringOf(text));
                const int32_t start = arg(args, 2).asInt();
                const int32_t end = arg(args, 3).asInt();
                if (start < 0 || end < start || static_cast<size_t>(end) > units.size()) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Appendable range");
                    return Value();
                }
                const std::u16string slice =
                    units.substr(static_cast<size_t>(start), static_cast<size_t>(end - start));
                writeThrough(host, writer, encodeWriterText(writer, slice));
                return Value::makeObject(writer);
            });
        registry.registerMethod(std::string(owner) + "->append(C)Ljava/lang/Appendable;",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (!writer) {
                    host.throwException("Ljava/lang/NullPointerException;", "Appendable receiver");
                    return Value();
                }
                const std::u16string unit{static_cast<char16_t>(arg(args, 1).asInt())};
                // 使用 CharsetEncoder 构造的 Writer 是"严格"模式：不可映射字符必须抛
                // UnmappableCharacterException，而不是静默替换（对应 Java 的
                // CodingErrorAction.REPORT 默认行为）。
                if (object(writer->getField("encoder"))) {
                    const auto encoding = javaStringOf(writer->getField("encoding"));
                    if (!canEncodeText(unit, encoding)) {
                        host.throwException("Ljava/nio/charset/UnmappableCharacterException;",
                                            "unmappable character");
                        return Value();
                    }
                }
                writeThrough(host, writer, encodeWriterText(writer, unit));
                return Value::makeObject(writer);
            });
        // write([CII)：字符数组切片，等价于 write(new String(chars, off, len))。
        registry.registerMethod(std::string(owner) + "->write([CII)V",
            [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (!writer) {
                    host.throwException("Ljava/lang/NullPointerException;", "Writer receiver");
                    return Value();
                }
                auto* chars = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
                if (!chars || chars->element_type != ValueType::CHAR) {
                    host.throwException("Ljava/lang/NullPointerException;", "Writer char array");
                    return Value();
                }
                const int32_t offset = arg(args, 2).asInt();
                const int32_t length = arg(args, 3).asInt();
                if (offset < 0 || length < 0 ||
                    static_cast<size_t>(offset) + static_cast<size_t>(length) > chars->length()) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Writer char range");
                    return Value();
                }
                std::u16string units;
                units.reserve(static_cast<size_t>(length));
                for (int32_t i = 0; i < length; ++i)
                    units.push_back(static_cast<char16_t>(chars->get(static_cast<size_t>(offset + i)).asInt()));
                writeThrough(host, writer, encodeWriterText(writer, units));
                return Value();
            });
        // BufferedWriter.newLine()：用 LF。参考 JVM 的 WriterContractProbe 期望 "\n"
        // （见 tests/java_file_probe.cpp 的期望字节 00 0a），不是 Windows 的 CRLF。
        if (std::string(owner) == std::string(kBufferedWriter) || std::string(owner) == std::string(kWriter)) {
            registry.registerMethod(std::string(owner) + "->newLine()V",
                [writeThrough, encodeWriterText](InterpreterHost& host, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
                    auto* writer = object(arg(args, 0));
                    if (!writer) return Value();
                    const std::u16string lf{u"\n"};
                    writeThrough(host, writer, encodeWriterText(writer, lf));
                    return Value();
                });
        }
    }
    // flush / close
    for (const auto* owner : {kFileWriter, kBufferedWriter, kOutputStreamWriter, kWriter}) {
        registry.registerMethod(std::string(owner) + "->flush()V",
            [commitWriter](InterpreterHost& host, const std::vector<Value>& args, const std::string&,
                           const std::string&) {
                commitWriter(host, object(arg(args, 0)), false);
                return Value();
            });
        registry.registerMethod(std::string(owner) + "->close()V",
            [commitWriter](InterpreterHost& host, const std::vector<Value>& args, const std::string&,
                           const std::string&) {
                commitWriter(host, object(arg(args, 0)), true);
                return Value();
            });
    }
    // getEncoding()：返回构造时记录的编码名；未显式指定 charset 的构造返回 null
    // （Java 语义：FileWriter/OutputStreamWriter 的平台默认构造器返回 null，不是 "UTF-8"）。
    for (const auto* owner : {kFileWriter, kOutputStreamWriter}) {
        registry.registerMethod(std::string(owner) + "->getEncoding()Ljava/lang/String;",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* writer = object(arg(args, 0));
                if (writer == nullptr) return Value::makeObject(nullptr);
                // 关闭后编码名不再可用（Java 语义）：getEncoding() 返回 null。
                if (writer->getField("closed").asBool()) return Value::makeObject(nullptr);
                const auto encoding = javaStringOf(writer->getField("encoding"));
                if (encoding.empty()) return Value::makeObject(nullptr);
                return Value::makeString(encoding);
            });
    }
    constexpr uint64_t multiplier = 0x5deece66d;
    constexpr uint64_t random_mask = (uint64_t{1} << 48) - 1;
    registry.registerMethod("Ljava/util/Random;", "<init>",
        [multiplier, random_mask](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const uint64_t seed = args.size() > 1 ? static_cast<uint64_t>(args[1].asLong()) : std::random_device{}();
            static_cast<JavaObject*>(arg(args, 0).asObject())->setField("seed", Value::makeLong((seed ^ multiplier) & random_mask));
            return Value();
        });
    const auto nextRandom = [multiplier, random_mask](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* random = static_cast<JavaObject*>(arg(args, 0).asObject());
        uint64_t seed = random->getField("seed").asLong();
        const auto next = [&](int bits) {
            seed = (seed * multiplier + 11) & random_mask;
            return static_cast<uint32_t>(seed >> (48 - bits));
        };
        if (args.size() == 1) {
            const auto number = next(32);
            random->setField("seed", Value::makeLong(seed));
            return Value::makeInt(static_cast<int32_t>(number));
        }
        const auto bound = args[1].asInt();
        if (bound <= 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Random.nextInt bound");
            return Value();
        }
        auto bits = next(31);
        uint32_t result = 0;
        if ((bound & (bound - 1)) == 0) {
            result = static_cast<uint32_t>((uint64_t{bits} * bound) >> 31);
        } else {
            result = bits % bound;
            while (bits - result + static_cast<uint32_t>(bound - 1) > 0x7fffffff) {
                bits = next(31);
                result = bits % bound;
            }
        }
        random->setField("seed", Value::makeLong(seed));
        return Value::makeInt(static_cast<int32_t>(result));
    };
    registry.registerMethod("Ljava/util/Random;->nextInt(I)I", nextRandom);
    registry.registerMethod("Ljava/util/Random;->nextInt()I", nextRandom);
    // nextLong/nextBoolean/nextDouble/nextBytes：此前完全缺失，BigInteger(int,Random)
    // 调用 nextBytes 会静默失败，导致随机数构造函数产出错误值。nextBytes 必须写
    // JavaArray::bytes（BYTE 数组的存储后端），写 elements 会得到全 0。
    const auto nextSeedRandom = [multiplier, random_mask](InterpreterHost& host,
                                                          const std::vector<Value>& args,
                                                          const std::string&, const std::string& method) {
        auto* random = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (!random) return Value();
        uint64_t seed = random->getField("seed").asLong();
        const auto next = [&](int bits) {
            seed = (seed * multiplier + 11) & random_mask;
            return static_cast<uint32_t>(seed >> (48 - bits));
        };
        if (method == "nextLong") {
            const int64_t hi = static_cast<int32_t>(next(32));
            const int64_t lo = static_cast<int32_t>(next(32));
            random->setField("seed", Value::makeLong(seed));
            return Value::makeLong((hi << 32) + lo);
        }
        if (method == "nextBoolean") {
            const auto result = next(1) != 0;
            random->setField("seed", Value::makeLong(seed));
            return Value::makeBool(result);
        }
        if (method == "nextDouble") {
            const auto hi = static_cast<uint64_t>(next(26));
            const auto lo = static_cast<uint64_t>(next(27));
            random->setField("seed", Value::makeLong(seed));
            return Value::makeDouble(static_cast<double>((hi << 27) + lo) / static_cast<double>(uint64_t{1} << 53));
        }
        // nextBytes([B)V
        auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (!buffer || buffer->element_type != ValueType::BYTE) {
            host.throwException("Ljava/lang/NullPointerException;", "Random.nextBytes array");
            return Value();
        }
        for (size_t i = 0; i < buffer->bytes.size();) {
            uint32_t value = next(32);
            for (int k = 0; k < 4 && i < buffer->bytes.size(); ++k, ++i)
                buffer->bytes[i] = static_cast<int8_t>(value >> (8 * k));
        }
        random->setField("seed", Value::makeLong(seed));
        return Value();
    };
    for (const char* sig : {"nextLong()J", "nextBoolean()Z", "nextDouble()D", "nextBytes([B)V"})
        registry.registerMethod(std::string("Ljava/util/Random;->") + sig, nextSeedRandom);

    const auto rotateInteger = [](InterpreterHost&, const std::vector<Value>& args,
                                  const std::string&, const std::string& method) {
        const auto value = static_cast<uint32_t>(arg(args, 0).asInt());
        auto distance = static_cast<uint32_t>(arg(args, 1).asInt());
        if (method == "rotateRight") distance = 0u - distance;
        const auto rotated = (value << (distance & 31)) | (value >> ((0u - distance) & 31));
        return Value::makeInt(static_cast<int32_t>(rotated));
    };
    registry.registerMethod(kInteger + "->rotateLeft(II)I", rotateInteger);
    registry.registerMethod(kInteger + "->rotateRight(II)I", rotateInteger);
    const auto rotateLong = [](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string& method) {
        const auto value = static_cast<uint64_t>(arg(args, 0).asLong());
        auto distance = static_cast<uint32_t>(arg(args, 1).asInt());
        if (method == "rotateRight") distance = 0u - distance;
        const auto rotated = (value << (distance & 63)) | (value >> ((0u - distance) & 63));
        return Value::makeLong(static_cast<int64_t>(rotated));
    };
    registry.registerMethod(kLong + "->rotateLeft(JI)J", rotateLong);
    registry.registerMethod(kLong + "->rotateRight(JI)J", rotateLong);
    registry.registerMethod(kInteger + "->numberOfLeadingZeros(I)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto bits = static_cast<uint32_t>(arg(args, 0).asInt());
            int zeros = 32;
            while (bits != 0) {
                bits >>= 1;
                --zeros;
            }
            return Value::makeInt(zeros);
        });
    registry.registerMethod(kInteger + "->compare(II)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto left = arg(args, 0).asInt();
            const auto right = arg(args, 1).asInt();
            return Value::makeInt((left > right) - (left < right));
        });
    registry.registerMethod(kInteger + "->toHexString(I)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            char buffer[8];
            const auto value = static_cast<uint32_t>(arg(args, 0).asInt());
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, 16);
            return Value::makeString(std::string(buffer, result.ptr));
        });
    registry.registerMethod(kLong + "->toHexString(J)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            char buffer[16];
            const auto value = static_cast<uint64_t>(arg(args, 0).asLong());
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, 16);
            return Value::makeString(std::string(buffer, result.ptr));
        });
    registry.registerMethod("Ljava/util/Objects;->requireNonNull(Ljava/lang/Object;)Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const Value& value = arg(args, 0);
            if (value.isNull() || value.type == ValueType::VOID ||
                (value.type == ValueType::INT && value.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "Objects.requireNonNull");
            }
            return value;
        });

    registry.registerMethod(std::string(kByteArrayInputStream) + "-><init>([B)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            initByteArrayInputStream(host, args, false);
            return Value();
        });
    registry.registerMethod(std::string(kByteArrayInputStream) + "-><init>([BII)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            initByteArrayInputStream(host, args, true);
            return Value();
        });
    registry.registerMethod(std::string(kByteArrayInputStream) + "->read()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
            return Value::makeInt(readByteArrayInputStream(stream));
        });

    // java.io.DataInputStream：XZ/zip 解压路径用它按大端读定长字段。
    // 持有底层 stream，逐个字节经 InputStream.read()I 取。
    const std::string kDataInput = "Ljava/io/DataInputStream;";
    registry.registerMethod(kDataInput + "-><init>(Ljava/io/InputStream;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!object(args[1])) {
                host.throwException("Ljava/lang/NullPointerException;", "DataInputStream source");
                return Value();
            }
            if (self) self->setField("source", args[1]);
            return Value();
        });
    // 读取一个字节；EOF 返回 -1。
    const auto dataNextByte = [](InterpreterHost& host, const std::vector<Value>& args) -> int {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        const auto source = self ? self->getField("source") : Value();
        if (!object(source)) {
            host.throwException("Ljava/io/IOException;", "DataInputStream source");
            return -1;
        }
        return host.callMethod("Ljava/io/InputStream;", "read", "()I", {source}).asInt();
    };
    const auto dataReadUnsignedByte = [dataNextByte](InterpreterHost& host,
                                                     const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        const auto value = dataNextByte(host, args);
        if (value < 0) host.throwException("Ljava/io/EOFException;", "Incomplete DataInputStream read");
        return Value::makeInt(value < 0 ? 0 : value);
    };
    registry.registerMethod(kDataInput + "->readUnsignedByte()I", dataReadUnsignedByte);
    registry.registerMethod(kDataInput + "->readByte()B", dataReadUnsignedByte);
    const auto dataReadBE = [dataNextByte](InterpreterHost& host, const std::vector<Value>& args,
                                           const std::string&, const std::string& method) {
        const int width = method == "readUnsignedShort" ? 2 : method == "readInt" ? 4 : 8;
        uint64_t value = 0;
        for (int i = 0; i < width; ++i) {
            const auto next = dataNextByte(host, args);
            if (next < 0) {
                host.throwException("Ljava/io/EOFException;", "Incomplete DataInputStream read");
                return Value();
            }
            value = (value << 8) | static_cast<uint64_t>(next & 0xff);
        }
        if (method == "readInt") return Value::makeInt(static_cast<int32_t>(value));
        if (method == "readLong") return Value::makeLong(static_cast<int64_t>(value));
        if (method == "readUnsignedShort") return Value::makeInt(static_cast<int32_t>(value));
        return Value::makeInt(static_cast<int32_t>(value));
    };
    for (const char* sig : {"readUnsignedShort()I", "readInt()I", "readLong()J"})
        registry.registerMethod(kDataInput + "->" + sig, dataReadBE);
    const auto dataReadFullyImpl = [](InterpreterHost& host, const std::vector<Value>& args,
                                      bool explicit_range) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (!buffer || buffer->element_type != ValueType::BYTE) {
            host.throwException("Ljava/lang/NullPointerException;", "DataInputStream byte array");
            return Value();
        }
        const int32_t offset = explicit_range ? arg(args, 2).asInt() : 0;
        const int32_t length = explicit_range ? arg(args, 3).asInt()
                                              : static_cast<int32_t>(buffer->length());
        if (offset < 0 || length < 0 ||
            static_cast<size_t>(offset) + static_cast<size_t>(length) > buffer->length()) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "DataInputStream byte range");
            return Value();
        }
        const auto source = self ? self->getField("source") : Value();
        if (length > 0 && !object(source)) {
            host.throwException("Ljava/io/IOException;", "DataInputStream source or byte array");
            return Value();
        }
        for (int32_t i = 0; i < length; ++i) {
            const auto next = host.callMethod("Ljava/io/InputStream;", "read", "()I", {source}).asInt();
            if (next < 0) {
                host.throwException("Ljava/io/EOFException;", "Invalid DataInputStream read count");
                return Value();
            }
            buffer->bytes[static_cast<size_t>(offset + i)] = static_cast<int8_t>(next & 0xff);
        }
        return Value();
    };
    registry.registerMethod(kDataInput + "->readFully([B)V",
        [dataReadFullyImpl](InterpreterHost& host, const std::vector<Value>& args,
                            const std::string&, const std::string&) {
            return dataReadFullyImpl(host, args, false);
        });
    registry.registerMethod(kDataInput + "->readFully([BII)V",
        [dataReadFullyImpl](InterpreterHost& host, const std::vector<Value>& args,
                            const std::string&, const std::string&) {
            return dataReadFullyImpl(host, args, true);
        });
    registry.registerMethod(kDataInput + "->skipBytes(I)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            const auto source = self ? self->getField("source") : Value();
            if (!object(source)) return Value::makeInt(0);
            const auto skipped = host.callMethod("Ljava/io/InputStream;", "skip", "(J)J",
                                                 {source, Value::makeLong(arg(args, 1).asLong())});
            return Value::makeInt(static_cast<int32_t>(skipped.asLong()));
        });

    // ---- java.util.zip.ZipFile / ZipEntry ----
    // 复用 JarReader（内置 DEFLATE，不依赖 zlib）。ZipFile 对象保存条目表与
    // 已解压内容；getInputStream 返回 ByteArrayInputStream，这样后续 read() 走既有路径。
    // 打开的 zip 读取器按路径缓存，close() 时移除。
    static std::unordered_map<std::string, std::shared_ptr<JarReader>> zipReaders;
    const std::string kZipFile = "Ljava/util/zip/ZipFile;";
    const std::string kZipEntry = "Ljava/util/zip/ZipEntry;";
    registry.registerMethod(kZipFile + "-><init>(Ljava/io/File;)V",
        [kZipFile, kZipEntry](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            auto* file = static_cast<JavaObject*>(arg(args, 1).asObject());
            if (!self || !file) {
                host.throwException("Ljava/lang/NullPointerException;", "ZipFile argument");
                return Value();
            }
            const auto path = javaStringOf(file->getField("path"));
            auto reader = std::make_shared<JarReader>();
            if (!reader->openFile(path)) {
                host.throwException("Ljava/util/zip/ZipException;", "Unable to open zip file");
                return Value();
            }
            self->setField("zipPath", Value::makeString(path));
            // 名字 -> 压缩方法/大小/CRC，供 isDirectory 与 getInputStream 使用。
            auto* names = host.newArray(ValueType::STRING, 0);
            auto* meta = host.newArray(ValueType::OBJECT, 0);
            for (const auto& entry : reader->entries()) {
                names->elements.push_back(Value::makeString(entry.name));
                meta->elements.push_back(Value::makeInt(static_cast<int>(entry.uncompressed_size)));
            }
            self->setField("names", Value::makeArray(names));
            self->setField("sizes", Value::makeArray(meta));
            zipReaders[path] = reader;
            return Value();
        });
    registry.registerMethod(kZipFile + "->getEntry(Ljava/lang/String;)Ljava/util/zip/ZipEntry;",
        [kZipFile, kZipEntry](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            const auto wanted = javaStringOf(arg(args, 1));
            if (!self) return Value::makeObject(nullptr);
            const auto path = javaStringOf(self->getField("zipPath"));
            const auto it = zipReaders.find(path);
            if (it == zipReaders.end() || !it->second) return Value::makeObject(nullptr);
            // ZIP 里目录条目通常带尾斜杠（"dir/"）。getEntry("dir") 在 Java 下找不到
            // 带斜杠的条目，但调用方普遍按"目录名不带斜杠"查询，因此两种写法都要认：
            // 先按原名查，找不到再试追加 '//' 的目录写法。
            const JarEntry* found = it->second->find(wanted);
            if (found == nullptr && !wanted.empty() && wanted.back() != '/')
                found = it->second->find(wanted + "/");
            if (found == nullptr && !wanted.empty() && wanted.back() == '/')
                found = it->second->find(wanted.substr(0, wanted.size() - 1));
            if (found == nullptr) return Value::makeObject(nullptr);
            auto* entry = host.newObject(kZipEntry);
            if (!entry) return Value::makeObject(nullptr);
            entry->setField("name", Value::makeString(found->name));
            entry->setField("zipPath", Value::makeString(path));
            entry->setField("isDir", Value::makeBool(
                !found->name.empty() && found->name.back() == '/'));
            entry->setField("size", Value::makeInt(static_cast<int32_t>(found->uncompressed_size)));
            return Value::makeObject(entry);
        });
    registry.registerMethod(kZipFile + "->getInputStream(Ljava/util/zip/ZipEntry;)Ljava/io/InputStream;",
        [kZipFile](InterpreterHost& host, const std::vector<Value>& args,
                                const std::string&, const std::string&) {
            auto* entry = static_cast<JavaObject*>(arg(args, 1).asObject());
            if (!entry) {
                host.throwException("Ljava/lang/NullPointerException;", "ZipFile entry");
                return Value();
            }
            const auto path = javaStringOf(entry->getField("zipPath"));
            const auto name = javaStringOf(entry->getField("name"));
            const auto it = zipReaders.find(path);
            if (it == zipReaders.end() || !it->second) {
                host.throwException("Ljava/util/zip/ZipException;", "Zip file is not open");
                return Value();
            }
            std::vector<uint8_t> content;
            if (!it->second->extract(name, content)) {
                host.throwException("Ljava/util/zip/ZipException;", "Unable to read zip entry");
                return Value();
            }
            auto* buffer = host.newArray(ValueType::BYTE, 0);
            buffer->class_name = "[B";
            buffer->bytes.assign(content.begin(), content.end());
            auto* stream = host.newObject(kByteArrayInputStream);
            if (!stream) return Value::makeObject(nullptr);
            stream->setField("buf", Value::makeObject(buffer));
            stream->setField("pos", Value::makeLong(0));
            stream->setField("count", Value::makeLong(static_cast<int64_t>(buffer->bytes.size())));
            return Value::makeObject(stream);
        });
    registry.registerMethod(kZipFile + "->close()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (self) zipReaders.erase(javaStringOf(self->getField("zipPath")));
            return Value();
        });
    registry.registerMethod(kZipEntry + "->isDirectory()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!self) return Value::makeBool(false);
            // 只按"名字以 / 结尾"判定目录。零长度的普通文件（如 dir/empty）不是目录，
            // 不能用 size==0 推断，否则会把空文件误判成目录。
            if (self->getField("isDir").asBool()) return Value::makeBool(true);
            const auto name = javaStringOf(self->getField("name"));
            return Value::makeBool(!name.empty() && name.back() == '/');
        });
    registry.registerMethod(kZipEntry + "->getName()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            return self ? self->getField("name") : Value::makeObject(nullptr);
        });
    registry.registerMethod(kZipEntry + "->getSize()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            return Value::makeLong(self ? self->getField("size").asInt() : 0);
        });

    // ---- PipedInputStream / PipedOutputStream ----
    // 单线程语义的简化实现：写端把字节追加到读端的 buf，读端按 pos/count 消费。
    // 真实 Java 会阻塞等待，但探针与 Spider 的用法都是"先写后读"，不阻塞即可。
    const std::string kPipedIn = "Ljava/io/PipedInputStream;";
    const std::string kPipedOut = "Ljava/io/PipedOutputStream;";
    registry.registerMethod(kPipedIn + "-><init>()V",
        [kPipedIn](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!self) return Value();
            self->class_name = kPipedIn;
            if (args.size() > 1 && args[1].asInt() < 0) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Negative initial size");
                return Value();
            }
            self->setField("buf", Value::makeObject(host.newArray(ValueType::BYTE, 0)));
            self->setField("pos", Value::makeLong(0));
            self->setField("count", Value::makeLong(0));
            return Value();
        });
    registry.registerMethod(kPipedOut + "-><init>(Ljava/io/PipedInputStream;)V",
        [kPipedIn](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            auto* sink = static_cast<JavaObject*>(arg(args, 1).asObject());
            if (!self || !sink) {
                host.throwException("Ljava/lang/NullPointerException;", "PipedOutputStream sink");
                return Value();
            }
            self->setField("sink", arg(args, 1));
            return Value();
        });
    registry.registerMethod(kPipedOut + "->write([BII)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            auto* sink = self ? static_cast<JavaObject*>(self->getField("sink").asObject()) : nullptr;
            if (!sink || !array || array->element_type != ValueType::BYTE) {
                host.throwException("Ljava/io/IOException;", "PipedOutputStream write");
                return Value();
            }
            auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(sink->getField("buf").asObject()));
            if (!buffer) return Value();
            const int32_t offset = arg(args, 2).asInt();
            const int32_t length = arg(args, 3).asInt();
            if (offset < 0 || length < 0 ||
                static_cast<size_t>(offset) + static_cast<size_t>(length) > array->length()) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "PipedOutputStream range");
                return Value();
            }
            for (int32_t i = 0; i < length; ++i) {
                if (buffer->bytes.size() == buffer->length()) {
                    // JavaArray 的 bytes 长度即 length，追加需重建。
                    auto* grown = host.newArray(ValueType::BYTE, 0);
                    grown->class_name = "[B";
                    grown->bytes = buffer->bytes;
                    buffer = grown;
                    sink->setField("buf", Value::makeObject(grown));
                }
                buffer->bytes.push_back(static_cast<int8_t>(array->bytes[static_cast<size_t>(offset + i)]));
            }
            sink->setField("count", Value::makeLong(static_cast<int64_t>(buffer->bytes.size())));
            return Value();
        });
    registry.registerMethod(kPipedOut + "->write(I)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            auto* sink = self ? static_cast<JavaObject*>(self->getField("sink").asObject()) : nullptr;
            if (!sink) {
                host.throwException("Ljava/io/IOException;", "PipedOutputStream write");
                return Value();
            }
            auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(sink->getField("buf").asObject()));
            if (!buffer) return Value();
            auto* grown = host.newArray(ValueType::BYTE, 0);
            grown->class_name = "[B";
            grown->bytes = buffer->bytes;
            grown->bytes.push_back(static_cast<int8_t>(arg(args, 1).asInt() & 0xff));
            sink->setField("buf", Value::makeObject(grown));
            sink->setField("count", Value::makeLong(static_cast<int64_t>(grown->bytes.size())));
            return Value();
        });
    registry.registerMethod(kPipedOut + "->write([B)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            auto* sink = self ? static_cast<JavaObject*>(self->getField("sink").asObject()) : nullptr;
            if (!sink || !array || array->element_type != ValueType::BYTE) return Value();
            auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(sink->getField("buf").asObject()));
            if (!buffer) return Value();
            auto* grown = host.newArray(ValueType::BYTE, 0);
            grown->class_name = "[B";
            grown->bytes = buffer->bytes;
            grown->bytes.insert(grown->bytes.end(), array->bytes.begin(), array->bytes.end());
            sink->setField("buf", Value::makeObject(grown));
            sink->setField("count", Value::makeLong(static_cast<int64_t>(grown->bytes.size())));
            return Value();
        });
    registry.registerMethod(kPipedOut + "->close()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (auto* sink = self ? static_cast<JavaObject*>(self->getField("sink").asObject()) : nullptr)
                sink->setField("closed", Value::makeBool(true));
            return Value();
        });
    registry.registerMethod(kPipedOut + "->flush()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod(kPipedIn + "->read()I",
        [kPipedIn](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!self || self->class_name != kPipedIn) return Value::makeInt(-1);
            auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(self->getField("buf").asObject()));
            const int64_t pos = self->getField("pos").asLong();
            if (!buffer || pos >= static_cast<int64_t>(buffer->bytes.size())) return Value::makeInt(-1);
            self->setField("pos", Value::makeLong(pos + 1));
            return Value::makeInt(static_cast<uint8_t>(buffer->bytes[static_cast<size_t>(pos)]));
        });
    registry.registerMethod(kPipedIn + "->available()I",
        [kPipedIn](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!self || self->class_name != kPipedIn) return Value::makeInt(0);
            auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(self->getField("buf").asObject()));
            const int64_t pos = self->getField("pos").asLong();
            if (!buffer) return Value::makeInt(0);
            return Value::makeInt(static_cast<int32_t>(
                static_cast<int64_t>(buffer->bytes.size()) - pos));
        });
    registry.registerMethod(kPipedIn + "->close()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (self) self->setField("closed", Value::makeBool(true));
            return Value();
        });

    // java.io.InputStream 的基类接口。callMethod 按给定类名精确分派、不做 receiver 回退，
    // 所以任何以 InputStream 静态类型调用的 read([BII)/read([B)/available/close/skip
    // 都必须在这里显式注册，否则会静默落到「未实现的内置方法」并返回 0。
    // 具体实现按 receiver 的真实类型分派到 ByteArrayInputStream / FileInputStream /
    // BufferedInputStream 等已有的读取函数。
    const auto inputStreamReadInto = [](InterpreterHost& host, const std::vector<Value>& args,
                                        bool explicit_range) {
        auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (!buffer || buffer->element_type != ValueType::BYTE) {
            host.throwException("Ljava/lang/NullPointerException;", "InputStream read buffer");
            return Value();
        }
        const int32_t offset = explicit_range ? arg(args, 2).asInt() : 0;
        const int32_t length = explicit_range ? arg(args, 3).asInt()
                                              : static_cast<int32_t>(buffer->length());
        if (offset < 0 || length < 0 ||
            static_cast<size_t>(offset) + static_cast<size_t>(length) > buffer->length()) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "InputStream read range");
            return Value();
        }
        if (length == 0) return Value::makeInt(0);
        int32_t read = 0;
        if (stream != nullptr && stream->class_name == kByteArrayInputStream) {
            for (; read < length; ++read) {
                const auto next = readByteArrayInputStream(stream);
                if (next < 0) break;
                buffer->bytes[static_cast<size_t>(offset + read)] = static_cast<int8_t>(next & 0xff);
            }
        } else if (auto* file = dynamic_cast<JavaFileInputStream*>(stream)) {
            const auto pos = file->position;
            read = static_cast<int32_t>(std::min<size_t>(static_cast<size_t>(length),
                                                         file->bytes.size() - pos));
            if (read > 0) {
                std::memcpy(buffer->bytes.data() + offset, file->bytes.data() + pos,
                            static_cast<size_t>(read));
                file->position = pos + static_cast<size_t>(read);
            }
        }
        // Java 语义：length>0 却一个字节都没读到 ⇒ 返回 -1（EOF）。
        // 返回 0 只在 length==0 时合法；内部调用方（如 GZIP 的 refill）依赖这个区分。
        return Value::makeInt(read > 0 ? read : -1);
    };
    // 注册到 InputStream 基类名 + 各具体流类名。callMethod 按给定类名精确分派、
    // 不做 receiver 回退，而 gzip/zip 等内部实现是按具体类名（如
    // Ljava/io/ByteArrayInputStream;）调用 read([BII) 的，只注册基类会静默失败。
    for (const char* read_owner : {"Ljava/io/InputStream;", kByteArrayInputStream,
                                   kFileInputStream, "Ljava/io/BufferedInputStream;"}) {
        for (const char* sig : {"([B)I", "([BII)I"}) {
            const bool explicit_range = std::string(sig) == "([BII)I";
            registry.registerMethod(std::string(read_owner) + "->read" + sig,
                [inputStreamReadInto, explicit_range](InterpreterHost& host, const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
                    return inputStreamReadInto(host, args, explicit_range);
                });
        }
    }
    registry.registerMethod("Ljava/io/InputStream;->read()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (stream != nullptr && stream->class_name == kByteArrayInputStream)
                return Value::makeInt(readByteArrayInputStream(stream));
            if (auto* file = dynamic_cast<JavaFileInputStream*>(stream)) {
                if (file->position >= file->bytes.size()) return Value::makeInt(-1);
                const auto byte = static_cast<uint8_t>(file->bytes[file->position++]);
                return Value::makeInt(byte);
            }
            return Value::makeInt(-1);
        });
    registry.registerMethod("Ljava/io/InputStream;->available()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (stream != nullptr && stream->class_name == kByteArrayInputStream)
                return Value::makeInt(availableByteArrayInputStream(stream));
            if (auto* file = dynamic_cast<JavaFileInputStream*>(stream))
                return Value::makeInt(static_cast<int32_t>(
                    std::min<size_t>(file->bytes.size() - file->position, INT32_MAX)));
            return Value::makeInt(0);
        });
    registry.registerMethod("Ljava/io/InputStream;->close()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod("Ljava/io/InputStream;->skip(J)J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
            const auto requested = arg(args, 1).asLong();
            if (requested <= 0) return Value::makeLong(0);
            if (auto* file = dynamic_cast<JavaFileInputStream*>(stream)) {
                const auto available_bytes = file->bytes.size() - file->position;
                const auto skipped = static_cast<size_t>(std::min<long long>(
                    requested, static_cast<long long>(available_bytes)));
                file->position += skipped;
                return Value::makeLong(static_cast<int64_t>(skipped));
            }
            return Value::makeLong(0);
        });

    registry.registerMethod(kFileInput + "-><init>(Ljava/io/File;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            auto* file = static_cast<JavaObject*>(arg(args, 1).asObject());
            const std::string path = file == nullptr ? std::string() : javaStringOf(file->getField("path"));
            if (path.empty() || !fsutil::readFile(path, self->bytes)) {
                host.throwException("Ljava/io/FileNotFoundException;", "Unable to open input file");
            }
            return Value();
        });
    registry.registerMethod(kFileInput + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            const std::string path = javaStringOf(arg(args, 1));
            if (path.empty() || !fsutil::readFile(path, self->bytes)) {
                host.throwException("Ljava/io/FileNotFoundException;", "Unable to open input file");
            }
            return Value();
        });
    registry.registerMethod(kFileInput + "->read()I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!stream || stream->closed) {
                host.throwException("Ljava/io/IOException;", "Input stream is closed");
                return Value();
            }
            if (stream->position >= stream->bytes.size()) return Value::makeInt(-1);
            return Value::makeInt(static_cast<unsigned char>(stream->bytes[stream->position++]));
        });

    const auto readFileBytes = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        auto* stream = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        auto* buffer = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (!stream || stream->closed) {
            host.throwException("Ljava/io/IOException;", "Input stream is closed");
            return Value();
        }
        if (!buffer || buffer->element_type != ValueType::BYTE) {
            host.throwException("Ljava/lang/NullPointerException;", "Input stream buffer");
            return Value();
        }
        const int32_t offset = args.size() == 4 ? arg(args, 2).asInt() : 0;
        const int32_t length = args.size() == 4 ? arg(args, 3).asInt() :
                               static_cast<int32_t>(buffer->length());
        if (offset < 0 || length < 0 || static_cast<size_t>(offset) > buffer->length() ||
            static_cast<size_t>(length) > buffer->length() - offset) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Input stream buffer range");
            return Value();
        }
        if (length == 0) return Value::makeInt(0);
        if (stream->position >= stream->bytes.size()) return Value::makeInt(-1);
        const size_t count = std::min(static_cast<size_t>(length),
                                      stream->bytes.size() - stream->position);
        for (size_t index = 0; index < count; ++index) {
            buffer->set(offset + index,
                        Value::makeInt(static_cast<uint8_t>(stream->bytes[stream->position++])));
        }
        return Value::makeInt(static_cast<int32_t>(count));
    };
    registry.registerMethod(kFileInput + "->read([B)I", readFileBytes);
    registry.registerMethod(kFileInput + "->read([BII)I", readFileBytes);
    registry.registerMethod(kFileInput + "->available()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* stream = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            return Value::makeInt(stream && !stream->closed
                ? static_cast<int32_t>(std::min<size_t>(stream->bytes.size() - stream->position,
                    static_cast<size_t>(std::numeric_limits<int32_t>::max()))) : 0);
        });
    registry.registerMethod(kFileInput + "->close()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (auto* stream = dynamic_cast<JavaFileInputStream*>(static_cast<JavaObject*>(arg(args, 0).asObject()))) {
                stream->closed = true;
                stream->bytes.clear();
            }
            return Value();
        });

    registry.registerMethod("Ljava/io/FileDescriptor;-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod("Ljava/io/FileDescriptor;->valid()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* fd = dynamic_cast<JavaFileDescriptor*>(object(arg(args, 0)));
            return Value::makeBool(fd && !fd->closed);
        });
    registry.registerMethod("Ljava/io/FileOutputStream;->getFD()Ljava/io/FileDescriptor;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
            if (!stream || !stream->fd) {
                host.throwException("Ljava/io/IOException;", "Missing file descriptor");
                return Value();
            }
            return Value::makeObject(stream->fd);
        });
    registry.registerMethod("Ljava/io/FileOutputStream;-><init>(Ljava/io/FileDescriptor;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
            auto* fd = dynamic_cast<JavaFileDescriptor*>(object(arg(args, 1)));
            if (!stream || !fd) {
                host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream descriptor");
                return Value();
            }
            stream->fd = fd;
            return Value();
        });
    const auto outputStreamInit = [](InterpreterHost& host, const std::vector<Value>& args,
                                     const std::string&, const std::string&) {
        auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
        auto* file = object(arg(args, 1));
        if (stream == nullptr || arg(args, 1).isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream path");
            return Value();
        }
        auto* fd = host.heap().create<JavaFileDescriptor>();
        fd->path = file != nullptr && file->class_name == "Ljava/io/File;"
                           ? javaStringOf(file->getField("path"))
                           : javaStringOf(arg(args, 1));
        if (fd->path.empty()) {
            host.throwException("Ljava/io/FileNotFoundException;", "Empty output file path");
            return Value();
        }

        const bool append = args.size() > 2 && arg(args, 2).asBool();
        if (append && fsutil::exists(fd->path)) {
            if (!fsutil::readFile(fd->path, fd->bytes)) {
                host.throwException("Ljava/io/IOException;", "Unable to read output file for append");
                return Value();
            }
        } else {
            // 非 append 语义必须截断：既清文件也清内存缓冲，否则复用同一路径时
            // 会把上一次写入的字节再写回去。
            fd->bytes.clear();
            if (!fsutil::writeFile(fd->path, "")) {
                host.throwException("Ljava/io/FileNotFoundException;", "Unable to open output file");
                return Value();
            }
        }
        fd->closed = false;
        stream->fd = fd;
        return Value();
    };
    for (const auto* signature : {"(Ljava/io/File;)V", "(Ljava/io/File;Z)V",
                                  "(Ljava/lang/String;)V", "(Ljava/lang/String;Z)V"}) {
        registry.registerMethod(std::string(kFileOutputStream) + "-><init>" + signature,
                                outputStreamInit);
    }

    const auto outputWrite = [](InterpreterHost& host, const std::vector<Value>& args,
                                const std::string&, const std::string&) {
        auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
        if (stream == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream receiver");
            return Value();
        }
        auto* fd = stream->fd;
        if (!fd || fd->closed) {
            host.throwException("Ljava/io/IOException;", "Output stream is closed");
            return Value();
        }
        if (arg(args, 1).type == ValueType::INT) {
            fd->bytes.push_back(static_cast<char>(arg(args, 1).asInt() & 0xff));
            return Value();
        }

        auto* array = dynamic_cast<JavaArray*>(object(arg(args, 1)));
        if (array == nullptr || array->element_type != ValueType::BYTE) {
            host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream byte array");
            return Value();
        }
        const bool sliced = args.size() == 4;
        const int32_t offset = sliced ? arg(args, 2).asInt() : 0;
        const int32_t length = sliced
                                   ? arg(args, 3).asInt()
                                   : static_cast<int32_t>(array->length());
        if (offset < 0 || length < 0 || static_cast<size_t>(offset) > array->length() ||
            static_cast<size_t>(length) > array->length() - static_cast<size_t>(offset)) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "FileOutputStream byte range");
            return Value();
        }
        fd->bytes.reserve(fd->bytes.size() + static_cast<size_t>(length));
        for (int32_t index = 0; index < length; ++index) {
            fd->bytes.push_back(static_cast<char>(array->get(static_cast<size_t>(offset + index)).asInt() & 0xff));
        }
        return Value();
    };
    for (const auto* owner : {kFileOutputStream, "Ljava/io/OutputStream;"}) {
        registry.registerMethod(owner, "write", outputWrite);
    }

    const auto outputFinish = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string& method) {
        auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
        if (stream == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream receiver");
            return Value();
        }
        auto* fd = stream->fd;
        if (!fd || fd->closed) return Value();
        if (method == "close") fd->closed = true;
        if (!fsutil::writeFile(fd->path, fd->bytes))
            host.throwException("Ljava/io/IOException;", "Unable to write output file");
        return Value();
    };
    for (const auto* owner : {kFileOutputStream, "Ljava/io/OutputStream;"}) {
        registry.registerMethod(std::string(owner) + "->flush()V", outputFinish);
        registry.registerMethod(std::string(owner) + "->close()V", outputFinish);
    }

    registry.registerMethod("Ljava/lang/Runtime;->getRuntime()Ljava/lang/Runtime;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            auto* klass = object(host.classObject("Ljava/lang/Runtime;"));
            if (!klass) return Value();
            if (!klass->hasField("@runtime"))
                klass->setField("@runtime", Value::makeObject(host.newObject("Ljava/lang/Runtime;")));
            return klass->getField("@runtime");
        });

    // Runtime.exec(String) tokenizes, it does not interpret a shell command.
    // Only run self-contained guest utilities. An Android helper or shell cannot
    // be started as a Windows program; report launch failure to the DEX caller.
    const auto guestExec = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
        const auto fail = [&](const char* type, const char* message) {
            host.throwException(type, message);
            return Value();
        };
        const auto& command = arg(args, 1);
        if (command.isNull() || command.type == ValueType::VOID)
            return fail("Ljava/lang/NullPointerException;", "Missing command");
        std::vector<std::string> words;
        if (auto* array = dynamic_cast<JavaArray*>(object(command))) {
            for (size_t i = 0; i < array->length(); ++i) {
                const auto word = array->get(i);
                if (word.isNull() || word.type == ValueType::VOID)
                    return fail("Ljava/lang/NullPointerException;", "Null command element");
                words.push_back(javaStringOf(word));
            }
        } else {
            const auto line = javaStringOf(command);
            if (line.empty()) return fail("Ljava/lang/IllegalArgumentException;", "Empty command");
            constexpr auto separators = " \t\n\r\f";
            for (auto begin = line.find_first_not_of(separators); begin != std::string::npos;) {
                const auto end = line.find_first_of(separators, begin);
                words.push_back(line.substr(begin, end - begin));
                if (end == std::string::npos) break;
                begin = line.find_first_not_of(separators, end);
            }
        }
        if (words.empty()) return fail("Ljava/lang/IndexOutOfBoundsException;", "Empty command array");
        for (const auto& word : words) {
            if (word.find('\0') != std::string::npos)
                return fail("Ljava/io/IOException;", "Invalid command argument");
        }
        if (auto* env = dynamic_cast<JavaArray*>(object(arg(args, 2)))) {
            for (size_t i = 0; i < env->length(); ++i) {
                const auto entry = env->get(i);
                if (entry.isNull() || entry.type == ValueType::VOID)
                    return fail("Ljava/lang/NullPointerException;", "Null environment entry");
            }
        }
        if (object(arg(args, 3)))
            return fail("Ljava/io/IOException;", "Guest working directory unavailable");
        auto utility = words.front();
        if (utility.rfind("/system/bin/", 0) == 0) utility.erase(0, sizeof("/system/bin/") - 1);
        std::string output;
        if (utility == "echo") {
            const bool newline = words.size() == 1 || words[1] != "-n";
            const size_t first = newline ? 1 : 2;
            for (size_t i = first; i < words.size(); ++i) {
                if (i != first) output += ' ';
                output += words[i];
            }
            if (newline) output += '\n';
        } else if (utility != "true" && utility != "false") {
            TVBOX_LOGD("java", "Guest Runtime.exec unavailable kind=%s",
                       utility == "sh" ? "shell" : "executable");
            return fail("Ljava/io/IOException;", "Android executable unavailable on this host");
        }
        auto* process = host.newObject("Ljava/lang/Process;");
        if (!process) return Value();
        process->setField("exitValue", Value::makeInt(utility == "false" ? 1 : 0));
        process->setField("stdout", makeBufferedInputStream(host, std::move(output)));
        process->setField("stderr", makeBufferedInputStream(host, {}));
        return Value::makeObject(process);
    };
    for (const auto* command : {"Ljava/lang/String;", "[Ljava/lang/String;"}) {
        for (const auto* extra : {"", "[Ljava/lang/String;", "[Ljava/lang/String;Ljava/io/File;"})
            registry.registerMethod(std::string("Ljava/lang/Runtime;->exec(") + command + extra +
                                    ")Ljava/lang/Process;", guestExec);
    }
    // The guest utilities above finish synchronously. No native process or
    // pipe handles are stored in mutable Java fields.
    for (const auto* method : {"waitFor()I", "exitValue()I", "isAlive()Z", "destroy()V",
                               "getInputStream()Ljava/io/InputStream;", "getErrorStream()Ljava/io/InputStream;"}) {
        registry.registerMethod(std::string("Ljava/lang/Process;->") + method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* process = object(arg(args, 0));
                if (!process || name == "destroy") return Value();
                if (name == "isAlive") return Value::makeBool(false);
                if (name == "getInputStream") return process->getField("stdout");
                if (name == "getErrorStream") return process->getField("stderr");
                return process->getField("exitValue");
            });
    }
    // A completed process has a closed stdin. Retain the same stream on repeat reads.
    registry.registerMethod("Ljava/lang/Process;->getOutputStream()Ljava/io/OutputStream;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* process = object(args[0]);
            if (!process->hasField("stdin")) {
                auto* stream = host.newObject(kBufferedOut);
                if (!stream) return Value();
                stream->setField("closed", Value::makeBool(true));
                process->setField("stdin", Value::makeObject(stream));
            }
            return process->getField("stdin");
        });

    const auto openDatabase = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string&) {
        auto* database = host.newObject(kSQLiteDatabase);
        if (database == nullptr) return Value();
        auto* file = object(arg(args, 1));
        const auto path = file != nullptr && file->class_name == "Ljava/io/File;"
                              ? javaStringOf(file->getField("path"))
                              : javaStringOf(arg(args, 1));
        database->setField("path", Value::makeString(path));
        database->setField("open", Value::makeBool(true));
        return Value::makeObject(database);
    };
    registry.registerMethod(kSQLiteDatabase + std::string("->openDatabase(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;I)Landroid/database/sqlite/SQLiteDatabase;"),
                            openDatabase);
    registry.registerMethod(kSQLiteDatabase + std::string("->openOrCreateDatabase(Ljava/lang/String;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;"),
                            openDatabase);
    registry.registerMethod(kSQLiteDatabase + std::string("->openOrCreateDatabase(Ljava/io/File;Landroid/database/sqlite/SQLiteDatabase$CursorFactory;)Landroid/database/sqlite/SQLiteDatabase;"),
                            openDatabase);
    registry.registerMethod(kSQLiteDatabase, "isOpen",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("open");
        });
    registry.registerMethod(kSQLiteDatabase, "getPath",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("path");
        });
    registry.registerMethod(kSQLiteDatabase, "close",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(arg(args, 0))->setField("open", Value::makeBool(false));
            return Value();
        });
    const auto emptyQuery = [](InterpreterHost& host, const std::vector<Value>&,
                               const std::string&, const std::string&) {
        auto* cursor = host.newObject("Landroid/database/sqlite/SQLiteDatabase$EmptyCursor;");
        if (cursor != nullptr) cursor->setField("closed", Value::makeBool(false));
        return Value::makeObject(cursor);
    };
    registry.registerMethod(kSQLiteDatabase + std::string("->rawQuery(Ljava/lang/String;[Ljava/lang/String;)Landroid/database/Cursor;"),
                            emptyQuery);
    registry.registerMethod(kSQLiteDatabase + std::string("->query(Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;"),
                            emptyQuery);
    registry.registerMethod(kSQLiteDatabase + std::string("->query(Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;"),
                            emptyQuery);
    const std::string kCursor = "Landroid/database/Cursor;";
    for (const auto* method : {"getCount", "getPosition", "getColumnIndex", "getColumnIndexOrThrow"}) {
        registry.registerMethod(kCursor, method,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value::makeInt(0);
            });
    }
    for (const auto* method : {"moveToFirst", "moveToLast", "moveToNext", "moveToPrevious",
                               "isFirst", "isLast", "isAfterLast", "isBeforeFirst"}) {
        registry.registerMethod(kCursor, method,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value::makeBool(false);
            });
    }
    for (const auto* method : {"getString", "getBlob"}) {
        registry.registerMethod(kCursor, method,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value::makeObject(nullptr);
            });
    }
    for (const auto* method : {"getShort", "getInt", "getLong"}) {
        registry.registerMethod(kCursor, method,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
                return Value::makeInt(0);
            });
    }
    registry.registerMethod(kCursor, "isNull",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(true);
        });
    registry.registerMethod(kCursor, "isClosed",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return object(arg(args, 0))->getField("closed");
        });
    registry.registerMethod(kCursor, "close",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            object(arg(args, 0))->setField("closed", Value::makeBool(true));
            return Value();
        });

    const auto inputReaderInit = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string&) {
        auto* reader = dynamic_cast<JavaTextReader*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        auto* input = static_cast<JavaObject*>(arg(args, 1).asObject());
        if (!reader || !input) {
            host.throwException("Ljava/lang/NullPointerException;", "InputStreamReader input");
            return Value();
        }
        if (args.size() > 2) {
            auto* charset = static_cast<JavaObject*>(arg(args, 2).asObject());
            reader->charset = charset != nullptr && charset->hasField("name")
                ? javaStringOf(charset->getField("name")) : javaStringOf(arg(args, 2));
        }
        reader->input = input;
        std::string bytes;
        constexpr size_t kMaxInputBytes = 64 * 1024 * 1024;
        while (bytes.size() < kMaxInputBytes) {
            const Value value = host.callMethod(input->class_name, "read", "()I",
                                                {Value::makeObject(input)});
            if (value.type == ValueType::VOID) {
                host.throwException("Ljava/io/IOException;", "Input stream read is not implemented");
                return Value();
            }
            const int32_t byte = value.asInt();
            if (byte < 0) break;
            bytes.push_back(static_cast<char>(byte & 0xff));
        }
        if (bytes.size() == kMaxInputBytes) {
            host.throwException("Ljava/io/IOException;", "Input stream exceeds reader limit");
            return Value();
        }
        reader->data = decodeTextBytes(bytes, reader->charset);
        return Value();
    };
    registry.registerMethod(kInputReader + "-><init>(Ljava/io/InputStream;)V", inputReaderInit);
    registry.registerMethod(kInputReader + "-><init>(Ljava/io/InputStream;Ljava/lang/String;)V", inputReaderInit);
    registry.registerMethod(kInputReader + "-><init>(Ljava/io/InputStream;Ljava/nio/charset/Charset;)V",
                            inputReaderInit);

    const auto bufferedReaderInit = [](InterpreterHost& host, const std::vector<Value>& args,
                                       const std::string&, const std::string&) {
        auto* reader = dynamic_cast<JavaTextReader*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        auto* input = static_cast<JavaObject*>(arg(args, 1).asObject());
        if (!reader || !input) {
            host.throwException("Ljava/lang/NullPointerException;", "BufferedReader input");
            return Value();
        }
        reader->input = input;
        if (auto* text = dynamic_cast<JavaTextReader*>(input)) {
            reader->data = text->data;
            reader->position = text->position;
            reader->charset = text->charset;
        } else if (auto* text = dynamic_cast<StringReader*>(input)) {
            reader->data = text->data;
            reader->position = text->position;
        } else {
            host.throwException("Ljava/lang/IllegalArgumentException;", "BufferedReader requires a Reader");
        }
        return Value();
    };
    registry.registerMethod(kBuffered + "-><init>(Ljava/io/Reader;)V", bufferedReaderInit);
    registry.registerMethod(kBuffered + "-><init>(Ljava/io/Reader;I)V", bufferedReaderInit);

    const auto textReaderOperation = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string& method) {
        auto* reader = dynamic_cast<JavaTextReader*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!reader) return Value();
        if (method == "close") {
            reader->closed = true;
            if (reader->input != nullptr) {
                host.callMethod(reader->input->class_name, "close", "()V",
                                {Value::makeObject(reader->input)});
            }
            reader->data.clear();
            return Value();
        }
        if (reader->closed) {
            host.throwException("Ljava/io/IOException;", "Reader is closed");
            return Value();
        }
        if (method == "ready") return Value::makeBool(reader->position < reader->data.size());
        if (method == "markSupported") return Value::makeBool(true);
        if (method == "mark") {
            reader->mark = reader->position;
            return Value();
        }
        if (method == "reset") {
            reader->position = reader->mark;
            return Value();
        }
        if (method == "skip") {
            const int64_t remaining = static_cast<int64_t>(reader->data.size() - reader->position);
            const int64_t count = std::clamp(arg(args, 1).asLong(), int64_t{0}, remaining);
            reader->position += static_cast<size_t>(count);
            return Value::makeLong(count);
        }
        if (method == "readLine") {
            if (reader->position >= reader->data.size()) return Value::makeObject(nullptr);
            const size_t start = reader->position;
            while (reader->position < reader->data.size() &&
                   reader->data[reader->position] != u'\n' && reader->data[reader->position] != u'\r') {
                ++reader->position;
            }
            const size_t end = reader->position;
            if (reader->position < reader->data.size() && reader->data[reader->position++] == u'\r' &&
                reader->position < reader->data.size() && reader->data[reader->position] == u'\n') {
                ++reader->position;
            }
            return Value::makeString(str::utf16ToUtf8(reader->data.substr(start, end - start)));
        }
        if (method != "read") return Value();
        if (args.size() == 1) {
            if (reader->position >= reader->data.size()) return Value::makeInt(-1);
            return Value::makeInt(reader->data[reader->position++]);
        }
        auto* chars = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (!chars || chars->element_type != ValueType::CHAR) {
            host.throwException("Ljava/lang/NullPointerException;", "Reader character buffer");
            return Value();
        }
        const int32_t offset = args.size() == 4 ? arg(args, 2).asInt() : 0;
        const int32_t length = args.size() == 4 ? arg(args, 3).asInt() :
                               static_cast<int32_t>(chars->length());
        if (offset < 0 || length < 0 || static_cast<size_t>(offset) > chars->length() ||
            static_cast<size_t>(length) > chars->length() - offset) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Reader character buffer range");
            return Value();
        }
        if (length == 0) return Value::makeInt(0);
        if (reader->position >= reader->data.size()) return Value::makeInt(-1);
        const size_t count = std::min(static_cast<size_t>(length),
                                      reader->data.size() - reader->position);
        for (size_t index = 0; index < count; ++index) {
            Value value(ValueType::CHAR);
            value.data.c = reader->data[reader->position++];
            chars->set(static_cast<size_t>(offset) + index, value);
        }
        return Value::makeInt(static_cast<int32_t>(count));
    };
    for (const std::string& type : {kInputReader, kBuffered}) {
        for (const char* method : {"read", "readLine", "skip", "ready", "mark", "reset", "markSupported", "close"}) {
            registry.registerMethod(type, method, textReaderOperation);
        }
    }
    for (const std::string& type : {std::string("Ljava/io/Reader;"), kInputReader, kBuffered}) {
        registry.registerMethod(type + "->read([C)I", textReaderOperation);
        registry.registerMethod(type + "->read([CII)I", textReaderOperation);
    }

    registry.registerMethod("Ljava/util/concurrent/locks/ReentrantLock;-><init>(Z)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* lock = dynamic_cast<JavaReentrantLock*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (lock) lock->setField("fair", Value::makeBool(arg(args, 1).asBool()));
            return Value();
        });
    const auto lockOperation = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string& method) {
        auto* self = dynamic_cast<JavaReentrantLock*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!self) {
            host.throwException("Ljava/lang/NullPointerException;", "ReentrantLock receiver");
            return Value();
        }
        const auto current = std::this_thread::get_id();
        if (method == "unlock") {
            {
                std::lock_guard<std::mutex> guard(self->state_mutex);
                if (self->owner != current || self->hold_count == 0) {
                    host.throwException("Ljava/lang/IllegalMonitorStateException;",
                                        "Current thread does not hold lock");
                    return Value();
                }
                if (--self->hold_count == 0) self->owner = std::thread::id{};
            }
            self->mutex.unlock();
            return Value();
        }
        if (method == "tryLock") {
            if (!self->mutex.try_lock()) return Value::makeBool(false);
        } else {
            self->mutex.lock();
        }
        {
            std::lock_guard<std::mutex> guard(self->state_mutex);
            self->owner = current;
            ++self->hold_count;
        }
        return method == "tryLock" ? Value::makeBool(true) : Value();
    };
    for (const char* method : {"lock", "lockInterruptibly", "unlock", "tryLock"}) {
        registry.registerMethod("Ljava/util/concurrent/locks/ReentrantLock;", method, lockOperation);
    }
    registry.registerMethod("Ljava/util/concurrent/locks/ReentrantLock;->isHeldByCurrentThread()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = dynamic_cast<JavaReentrantLock*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!self) return Value::makeBool(false);
            std::lock_guard<std::mutex> guard(self->state_mutex);
            return Value::makeBool(self->owner == std::this_thread::get_id() && self->hold_count > 0);
        });
    registry.registerMethod("Ljava/util/concurrent/locks/ReentrantLock;->getHoldCount()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = dynamic_cast<JavaReentrantLock*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!self) return Value::makeInt(0);
            std::lock_guard<std::mutex> guard(self->state_mutex);
            return Value::makeInt(self->owner == std::this_thread::get_id() ? self->hold_count : 0);
        });
    registry.registerMethod("Ljava/util/concurrent/locks/ReentrantLock;->isLocked()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = dynamic_cast<JavaReentrantLock*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!self) return Value::makeBool(false);
            std::lock_guard<std::mutex> guard(self->state_mutex);
            return Value::makeBool(self->hold_count > 0);
        });

    for (const std::string type : {kBufferedOut, kDataOut}) {
        for (const auto* sig : {"<init>(Ljava/io/OutputStream;)V", "write(I)V", "write([B)V", "write([BII)V", "flush()V", "close()V"})
            registry.registerMethod(type + "->" + sig, filterOutput);
    }
    registry.registerMethod(std::string(kBufferedOut) + "-><init>(Ljava/io/OutputStream;I)V", filterOutput);
    registry.registerMethod(std::string(kDataOut) + "->writeBytes(Ljava/lang/String;)V", filterOutput);
    registry.registerMethod(std::string(kDataOut) + "->size()I", filterOutput);
    registry.registerMethod(kByteStream, "<init>", [](InterpreterHost& host,
                                                      const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (self != nullptr) {
            self->setField("buf", Value::makeObject(host.newArray(ValueType::BYTE, 0)));
        }
        return Value();
    });
    // Unlike file streams, closing ByteArrayOutputStream does not invalidate its buffer.
    for (const auto* method : {"close", "flush"}) {
        registry.registerMethod(kByteStream + "->" + method + "()V",
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    }
    for (const auto* method : {"size", "reset"}) {
        registry.registerMethod(kByteStream + "->" + method + (std::string(method) == "size" ? "()I" : "()V"),
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* self = object(arg(args, 0));
                auto* buffer = self ? dynamic_cast<JavaArray*>(object(self->getField("buf"))) : nullptr;
                if (name == "size") return Value::makeInt(buffer ? static_cast<int32_t>(buffer->bytes.size()) : 0);
                if (buffer) buffer->bytes.clear();
                return Value();
            });
    }
    registry.registerMethod(kByteStream + "->write(I)V", [](InterpreterHost&, const std::vector<Value>& args,
                                                           const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = self == nullptr ? nullptr : static_cast<JavaArray*>(self->getField("buf").asObject());
        // BYTE 数组的唯一真实存储是 JavaArray::bytes（value.cpp 的 length/get/set 只用它），
        // elements 对 BYTE 类型是空的；写 elements 会让 toByteArray 恒读回 0 字节。
        if (buffer != nullptr) buffer->bytes.push_back(static_cast<int8_t>(arg(args, 1).asInt() & 0xff));
        return Value();
    });
    registry.registerMethod(kByteStream, "toByteArray", [](InterpreterHost& host,
                                                          const std::vector<Value>& args,
                                                          const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = self == nullptr ? nullptr : static_cast<JavaArray*>(self->getField("buf").asObject());
        JavaArray* result = host.newArray(ValueType::BYTE, 0);
        if (!result) return Value();
        result->class_name = "[B";
        if (buffer != nullptr) result->bytes = buffer->bytes;
        return Value::makeObject(result);
    });

    for (const char* type : {"Ljava/lang/Throwable;", "Ljava/lang/Exception;", "Ljava/lang/RuntimeException;",
                             "Ljava/lang/IllegalStateException;", "Ljava/lang/IllegalArgumentException;",
                             "Ljava/lang/SecurityException;", "Ljava/io/IOException;", "Ljava/net/UnknownHostException;"}) {
        registry.registerMethod(std::string(type) + "-><init>(Ljava/lang/String;)V",
                                [](InterpreterHost&, const std::vector<Value>& args,
                                   const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (self != nullptr) self->setField("detailMessage", arg(args, 1));
            return Value();
        });
    }

    const auto throwableMessage = [](InterpreterHost&, const std::vector<Value>& args,
                                     const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        return self ? self->getField("detailMessage") : Value::makeObject(nullptr);
    };
    registry.registerMethod("Ljava/lang/Throwable;->getMessage()Ljava/lang/String;", throwableMessage);
    registry.registerMethod("Ljava/io/IOException;->getMessage()Ljava/lang/String;", throwableMessage);
    registry.registerMethod("Ljava/net/UnknownHostException;->getMessage()Ljava/lang/String;", throwableMessage);
    registry.registerMethod("Ljava/lang/RuntimeException;-><init>(Ljava/lang/Throwable;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            const auto* cause = object(args[1]);
            self->setField("cause", args[1]);
            if (cause != nullptr) {
                auto type = cause->class_name.substr(1, cause->class_name.size() - 2);
                std::replace(type.begin(), type.end(), '/', '.');
                const auto message = cause->getField("detailMessage");
                if (!message.isNull() && message.type != ValueType::VOID) type += ": " + javaStringOf(message);
                self->setField("detailMessage", Value::makeString(type));
            }
            return Value();
        });
    const auto throwableCause = [](InterpreterHost&, const std::vector<Value>& args,
                                   const std::string&, const std::string&) {
        auto* self = object(arg(args, 0));
        return self ? self->getField("cause") : Value::makeObject(nullptr);
    };
    registry.registerMethod("Ljava/lang/Throwable;->getCause()Ljava/lang/Throwable;", throwableCause);
    registry.registerMethod("Ljava/lang/ExceptionInInitializerError;->getException()Ljava/lang/Throwable;",
                            throwableCause);
    registry.registerMethod("Ljava/lang/ExceptionInInitializerError;-><init>(Ljava/lang/Throwable;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (auto* self = object(arg(args, 0))) self->setField("cause", arg(args, 1));
            return Value();
        });
    registry.registerMethod("Ljava/lang/Throwable;->initCause(Ljava/lang/Throwable;)Ljava/lang/Throwable;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!self || !self->getField("cause").isNull()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Cause is already initialized");
                return Value();
            }
            self->setField("cause", arg(args, 1));
            return arg(args, 0);
        });
    registry.registerMethod("Ljava/lang/Throwable;->printStackTrace()V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            // The exception message may contain cookies, signed URLs or private configuration.
            if (const auto* error = object(arg(args, 0)))
                TVBOX_LOGD("java", "printStackTrace: %s (detail redacted)", error->class_name.c_str());
            return Value();
        });
    for (const char* method : {"print", "println"}) {
        registry.registerMethod(std::string("Ljava/io/PrintStream;->") + method + "(Ljava/lang/String;)V",
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& method) {
                TVBOX_LOGD("java", "PrintStream.%s: %zu bytes (redacted)", method.c_str(), javaStringOf(arg(args, 1)).size());
                return Value();
            });
    }

    // ---------------- Object ----------------

    registry.registerMethod(kObject, "<init>", [](InterpreterHost&, const std::vector<Value>&,
                                                 const std::string&, const std::string&) {
        return Value();
    });

    registry.registerMethod(kObject, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        if (args.empty()) return Value::makeString("");
        const Value& self = args[0];
        if (self.type == ValueType::STRING) return Value::makeString(self.stringValue());

        auto* object = static_cast<JavaObject*>(self.asObject());
        if (object == nullptr) return Value::makeString("null");

        if (auto* string = dynamic_cast<JavaString*>(object)) {
            return Value::makeString(string->value);
        }
        return Value::makeString(object->toString());
    });

    registry.registerMethod(kObject, "hashCode", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        if (args.empty()) return Value::makeInt(0);
        const Value& self = args[0];
        if (self.type == ValueType::STRING) {
            int32_t hash = 0;
            for (char c : self.stringValue()) hash = 31 * hash + static_cast<unsigned char>(c);
            return Value::makeInt(hash);
        }
        auto* object = static_cast<JavaObject*>(self.asObject());
        return Value::makeInt(object != nullptr ? object->hashCode() : 0);
    });

    registry.registerMethod(kObject, "equals", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        const Value& self = arg(args, 0);
        const Value& other = arg(args, 1);
        if (self.type == ValueType::STRING && other.type == ValueType::STRING) {
            return Value::makeBool(self.stringValue() == other.stringValue());
        }
        return Value::makeBool(self.asObject() != nullptr &&
                               self.asObject() == other.asObject());
    });

    registry.registerMethod(kObject, "getClass", [](InterpreterHost& host,
                                                          const std::vector<Value>& args,
                                                          const std::string&, const std::string&) {
        const Value& receiver = arg(args, 0);
        std::string class_name;
        JavaObject* instance = nullptr;
        if (receiver.type == ValueType::STRING) {
            class_name = "Ljava/lang/String;";
        } else if (receiver.type == ValueType::OBJECT || receiver.type == ValueType::ARRAY) {
            instance = static_cast<JavaObject*>(receiver.asObject());
            if (instance != nullptr) class_name = instance->class_name;
        }
        return host.classObject(class_name, instance != nullptr ? instance->defining_loader : nullptr);
    });

    // ---------------- Class ----------------

    registry.registerMethod(kClass, "getClassLoader", [](InterpreterHost&,
                                                         const std::vector<Value>& args,
                                                         const std::string&, const std::string&) {
        auto* class_object = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (class_object == nullptr) return Value::makeObject(nullptr);
        const auto loader = class_object->getField("classLoader");
        return loader.type == ValueType::VOID ? Value::makeObject(nullptr) : loader;
    });

    // Resource lookup is parent-first. Keep the owner on each URL so that duplicate
    // names resolve to the right archive, and only extract bytes on openStream().
    const auto resources = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string& method) {
        const bool system = method.rfind("getSystem", 0) == 0;
        const auto loader = system ? host.systemClassLoader() : arg(args, 0);
        const auto& key = arg(args, system ? 0 : 1);
        if (javaNullReference(key)) {
            host.throwException("Ljava/lang/NullPointerException;", "ClassLoader resource name");
            return Value();
        }
        const auto name = javaStringOf(key);
        if (method == "getResourceAsStream" || method == "getSystemResourceAsStream") {
            return host.openLoaderResource(loader, name);
        }
        const bool multiple = method == "getResources" || method == "getSystemResources";
        auto* entries = multiple ? host.newList() : nullptr;
        for (const auto& owner : host.resourceLoaders(loader, name)) {
            auto* url = host.newObject("Ljava/net/URL;");
            url->setField("_resourceLoader", owner);
            url->setField("_resourceName", Value::makeString(name));
            url->setField("_url", Value::makeString("jar:tvbox:archive!/" + str::urlEncode(name)));
            if (!multiple) return Value::makeObject(url);
            entries->add(Value::makeObject(url));
        }
        if (!multiple) return Value::makeObject(nullptr);
        auto* enumeration = host.newObject("Ljava/util/Enumeration;");
        enumeration->setField("entries", Value::makeObject(entries));
        enumeration->setField("index", Value::makeInt(0));
        return Value::makeObject(enumeration);
    };
    for (const std::string prefix : {"get", "getSystem"}) {
        const auto base = "Ljava/lang/ClassLoader;->" + prefix;
        registry.registerMethod(base + "Resources(Ljava/lang/String;)Ljava/util/Enumeration;", resources);
        registry.registerMethod(base + "Resource(Ljava/lang/String;)Ljava/net/URL;", resources);
        registry.registerMethod(base + "ResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;", resources);
    }
    const auto enumerate = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string& method) {
        auto* self = object(arg(args, 0));
        auto* entries = self ? dynamic_cast<JavaList*>(object(self->getField("entries"))) : nullptr;
        const auto index = self ? self->getField("index").asInt() : 0;
        const bool more = entries && index >= 0 && static_cast<size_t>(index) < entries->size();
        if (method == "hasMoreElements") return Value::makeBool(more);
        if (!more) {
            host.throwException("Ljava/util/NoSuchElementException;", "Enumeration exhausted");
            return Value();
        }
        self->setField("index", Value::makeInt(index + 1));
        return entries->get(static_cast<size_t>(index));
    };
    registry.registerMethod("Ljava/util/Enumeration;->hasMoreElements()Z", enumerate);
    registry.registerMethod("Ljava/util/Enumeration;->nextElement()Ljava/lang/Object;", enumerate);

    registry.registerMethod("Ljava/lang/ClassLoader;-><init>()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (!args.empty()) {
                if (auto* loader = static_cast<JavaObject*>(args[0].asObject())) {
                    loader->setField("parent", host.systemClassLoader());
                }
            }
            return Value();
        });
    registry.registerMethod("Ljava/lang/ClassLoader;-><init>(Ljava/lang/ClassLoader;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() > 1) {
                if (auto* loader = static_cast<JavaObject*>(args[0].asObject())) {
                    const Value parent = args[1].type == ValueType::INT && args[1].asInt() == 0
                        ? Value::makeObject(nullptr) : args[1];
                    loader->setField("parent", parent);
                }
            }
            return Value();
        });
    registry.registerMethod("Ldalvik/system/DexClassLoader;-><init>(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() > 4) {
                if (auto* loader = static_cast<JavaObject*>(args[0].asObject())) {
                    const Value parent = args[4].type == ValueType::INT && args[4].asInt() == 0
                        ? Value::makeObject(nullptr) : args[4];
                    loader->setField("parent", parent);
                    loader->setField("dexPath", args[1]);
                    loader->setField("optimizedDirectory", args[2]);
                    loader->setField("librarySearchPath", args[3]);
                }
            }
            return Value();
        });
    registry.registerMethod("Ljava/lang/ClassLoader;->loadClass(Ljava/lang/String;)Ljava/lang/Class;",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 2) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "ClassLoader.loadClass arguments");
                return Value();
            }
            return host.loadClass(args[0], args[1], false);
        });
    registry.registerMethod("Ljava/lang/ClassLoader;->loadClass(Ljava/lang/String;Z)Ljava/lang/Class;",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 3) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "ClassLoader.loadClass arguments");
                return Value();
            }
            return host.loadClass(args[0], args[1], args[2].asBool());
        });
    registry.registerMethod("Ljava/lang/ClassLoader;", "findLoadedClass",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 2) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "ClassLoader.findLoadedClass arguments");
                return Value();
            }
            return host.findLoadedClass(args[0], args[1]);
        });
    registry.registerMethod("Ljava/lang/ClassLoader;", "findClass",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 2) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "ClassLoader.findClass arguments");
                return Value();
            }
            host.throwException("Ljava/lang/ClassNotFoundException;", javaStringOf(args[1]));
            return Value();
        });
    registry.registerMethod("Ldalvik/system/DexClassLoader;->findClass(Ljava/lang/String;)Ljava/lang/Class;",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 2) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "DexClassLoader.findClass arguments");
                return Value();
            }
            return host.findClass(args[0], args[1]);
        });
    registry.registerMethod("Ljava/lang/ClassLoader;", "resolveClass",
        [](InterpreterHost& host, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.size() < 2 || args[1].isNull() || args[1].type == ValueType::VOID ||
                (args[1].type == ValueType::INT && args[1].asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "ClassLoader.resolveClass class");
                return Value();
            }
            host.resolveClass(args[1]);
            return Value();
        });
    registry.registerMethod("Ljava/lang/ClassLoader;", "getParent",
        [](InterpreterHost&, const std::vector<Value>& args,
           const std::string&, const std::string&) {
            if (args.empty()) return Value::makeObject(nullptr);
            auto* loader = static_cast<JavaObject*>(args[0].asObject());
            if (!loader) return Value::makeObject(nullptr);
            const auto parent = loader->getField("parent");
            return parent.type == ValueType::VOID ? Value::makeObject(nullptr) : parent;
        });

    registry.registerMethod(kClass, "getName", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        auto* object = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (object == nullptr) return Value::makeString("");
        std::string name = object->getField("name").asString();
        // "Ljava/lang/String;" -> "java.lang.String"
        if (name.size() > 2 && name.front() == 'L' && name.back() == ';') {
            name = name.substr(1, name.size() - 2);
            name = str::replaceAll(name, "/", ".");
        }
        return Value::makeString(name);
    });

    // ---------------- System ----------------

    // Android library paths are guest paths, never paths for the Windows loader.
    // Packaged JNI methods are resolved separately by the interpreter. There is
    // no external guest linker, so callers must see a catchable linkage failure.
    registry.registerMethod(kSystem + "->load(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto path = arg(args, 0);
            if (path.isNull() || path.type == ValueType::VOID) {
                host.throwException("Ljava/lang/NullPointerException;", "Missing library path");
            } else {
                const auto name = javaStringOf(path);
                host.throwException("Ljava/lang/UnsatisfiedLinkError;", name.empty() || name.front() != '/'
                    ? "Expected an absolute Android library path" : "External Android library unavailable");
            }
            return Value();
        });
    registry.registerMethod(kSystem, "currentTimeMillis", [](InterpreterHost&,
                                                             const std::vector<Value>&,
                                                             const std::string&, const std::string&) {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return Value::makeLong(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    });

    registry.registerMethod(kSystem, "nanoTime", [](InterpreterHost&, const std::vector<Value>&,
                                                    const std::string&, const std::string&) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return Value::makeLong(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    });

    // Keep the live Properties map on this VM's System class. Never mutate OS properties.
    const auto systemProperties = [](InterpreterHost& host) -> JavaMap* {
        auto* system = object(host.classObject("Ljava/lang/System;"));
        if (!system) return nullptr;
        if (auto* saved = dynamic_cast<JavaMap*>(object(system->getField("@properties")))) return saved;
        auto* map = host.newMap();
        if (!map) return nullptr;
        map->class_name = "Ljava/util/Properties;";
        map->put("line.separator", Value::makeString("\n"));
        map->put("file.separator", Value::makeString("\\"));
        map->put("path.separator", Value::makeString(";"));
        map->put("user.dir", Value::makeString(fsutil::executableDirectory()));
        map->put("java.version", Value::makeString("1.8.0"));
        map->put("os.name", Value::makeString("Windows"));
        map->put("file.encoding", Value::makeString("UTF-8"));
        system->setField("@properties", Value::makeObject(map));
        return map;
    };
    registry.registerMethod(kSystem + "->getProperties()Ljava/util/Properties;",
        [systemProperties](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(systemProperties(host));
        });
    const auto property = [systemProperties](InterpreterHost& host, const std::vector<Value>& args,
                                              const std::string& owner, const std::string& method) {
        const bool system = owner == "Ljava/lang/System;";
        const size_t offset = system ? 0 : 1;
        auto* props = system ? systemProperties(host) : dynamic_cast<JavaMap*>(object(args[0]));
        const auto missing = [](const Value& v) { return v.isNull() || (v.type == ValueType::INT && !v.asInt()); };
        if (!props || missing(arg(args, offset)) || (method == "setProperty" && missing(arg(args, offset+1)))) {
            host.throwException("Ljava/lang/NullPointerException;", "Null property key or value");
            return Value();
        }
        const auto key = javaStringOf(args[offset]);
        if (system && key.empty()) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Empty property key");
            return Value();
        }
        const auto previous = props->get(key);
        if (method == "getProperty") {
            if (previous.type == ValueType::STRING || dynamic_cast<JavaString*>(object(previous))) return previous;
            return args.size() > offset + 1 && !missing(args.back()) ? args.back() : Value::makeObject(nullptr);
        }
        if (method == "setProperty") props->put(key, args[offset+1]);
        else props->remove(key);
        return previous.type == ValueType::VOID ? Value::makeObject(nullptr) : previous;
    };
    for (const std::string type : {kSystem, std::string("Ljava/util/Properties;")}) {
        registry.registerMethod(type + "->getProperty(Ljava/lang/String;)Ljava/lang/String;", property);
        registry.registerMethod(type + "->getProperty(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", property);
        registry.registerMethod(type + "->setProperty(Ljava/lang/String;Ljava/lang/String;)" +
                                (type == kSystem ? "Ljava/lang/String;" : "Ljava/lang/Object;"), property);
    }
    registry.registerMethod(kSystem + "->clearProperty(Ljava/lang/String;)Ljava/lang/String;", property);

    registry.registerMethod(kSystem, "getenv", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        const std::string key = javaStringOf(arg(args, 0));
        const char* value = std::getenv(key.c_str());
        return Value::makeString(value != nullptr ? value : "");
    });

    registry.registerMethod(kSystem, "arraycopy", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        auto* source = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        const int32_t source_pos = arg(args, 1).asInt();
        auto* target = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 2).asObject()));
        const int32_t target_pos = arg(args, 3).asInt();
        const int32_t length = arg(args, 4).asInt();

        if (source != nullptr && target != nullptr && source_pos >= 0 && target_pos >= 0 &&
            length > 0) {
            // BYTE 数组的存储是 bytes，elements 恒为空；走 get/set 才能覆盖两种后端
            // （直接操作 elements 会让 byte[] 的 arraycopy 静默变成空操作）。
            for (int32_t i = 0; i < length; ++i) {
                const size_t from = static_cast<size_t>(source_pos + i);
                const size_t to = static_cast<size_t>(target_pos + i);
                if (from >= source->length() || to >= target->length()) break;
                target->set(to, source->get(from));
            }
        }
        return Value();
    });

    registry.registerMethod(kSystem, "exit", [](InterpreterHost&, const std::vector<Value>&,
                                                const std::string&, const std::string&) {
        return Value();
    });

    // ---------------- Math ----------------

    auto registerMathBinary = [&registry, &kMath](const std::string& name,
                                                  double (*operation)(double, double),
                                                  int64_t (*intOperation)(int64_t, int64_t)) {
        registry.registerMethod(kMath, name, [name, operation, intOperation](
                                                InterpreterHost&, const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
            const Value& left = arg(args, 0);
            const Value& right = arg(args, 1);
            const NumberKind kind = kindOf(left);

            if (kind == NumberKind::Int) {
                if (left.type != ValueType::LONG && right.type != ValueType::LONG) {
                    const int32_t x = left.asInt();
                    const int32_t y = right.asInt();
                    if (intOperation != nullptr) {
                        return Value::makeInt(static_cast<int32_t>(intOperation(x, y)));
                    }
                    return Value::makeInt(static_cast<int32_t>(operation(x, y)));
                }
            }
            if (kind == NumberKind::Int || kind == NumberKind::Long) {
                const int64_t x = left.asLong();
                const int64_t y = right.asLong();
                if (intOperation != nullptr) {
                    return Value::makeLong(intOperation(x, y));
                }
                return Value::makeLong(static_cast<int64_t>(operation(
                    static_cast<double>(x), static_cast<double>(y))));
            }
            return Value::makeDouble(operation(left.asDouble(), right.asDouble()));
        });
    };

    registerMathBinary("max", [](double a, double b) { return a > b ? a : b; },
                       [](int64_t a, int64_t b) { return a > b ? a : b; });
    registerMathBinary("min", [](double a, double b) { return a < b ? a : b; },
                       [](int64_t a, int64_t b) { return a < b ? a : b; });
    registerMathBinary("pow", [](double a, double b) { return std::pow(a, b); }, nullptr);

    registry.registerMethod(kMath, "abs", [](InterpreterHost&, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        if (value.type == ValueType::LONG) {
            return Value::makeLong(value.asLong() < 0 ? -value.asLong() : value.asLong());
        }
        if (value.type == ValueType::DOUBLE || value.type == ValueType::FLOAT) {
            return Value::makeDouble(std::fabs(value.asDouble()));
        }
        const int32_t number = value.asInt();
        return Value::makeInt(number < 0 ? -number : number);
    });

    registry.registerMethod(kMath + "->log(D)D", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        return Value::makeDouble(std::log(arg(args, 0).asDouble()));
    });

    registry.registerMethod(kMath, "sqrt", [](InterpreterHost&, const std::vector<Value>& args,
                                              const std::string&, const std::string&) {
        return Value::makeDouble(std::sqrt(arg(args, 0).asDouble()));
    });

    registry.registerMethod(kMath, "round", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        if (value.type == ValueType::DOUBLE || value.type == ValueType::FLOAT) {
            return Value::makeLong(static_cast<int64_t>(std::llround(value.asDouble())));
        }
        return Value::makeInt(value.asInt());
    });

    registry.registerMethod(kMath, "floor", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        return Value::makeDouble(std::floor(arg(args, 0).asDouble()));
    });

    registry.registerMethod(kMath, "ceil", [](InterpreterHost&, const std::vector<Value>& args,
                                              const std::string&, const std::string&) {
        return Value::makeDouble(std::ceil(arg(args, 0).asDouble()));
    });

    registry.registerMethod(kMath, "random", [](InterpreterHost&, const std::vector<Value>&,
                                                const std::string&, const std::string&) {
        return Value::makeDouble(static_cast<double>(std::rand()) / (RAND_MAX + 1.0));
    });

    // ---------------- 包装类 ----------------

    registry.registerMethod(kInteger + "->parseInt(Ljava/lang/String;I)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto input = str::utf8ToUtf16(javaStringOf(arg(args, 0)));
            const int radix = arg(args, 1).asInt();
            const bool negative = !input.empty() && input.front() == u'-';
            size_t index = !input.empty() && (negative || input.front() == u'+') ? 1 : 0;
            bool valid = radix >= 2 && radix <= 36 && index < input.size();
            const int64_t limit = static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + negative;
            int64_t number = 0;
            for (; valid && index < input.size(); ++index) {
                const int digit = host.callMethod("Ljava/lang/Character;", "digit", "(CI)I",
                    {Value::makeInt(input[index]), Value::makeInt(radix)}).asInt();
                number = number * radix + digit;
                valid = digit >= 0 && number <= limit;
            }
            if (!valid) {
                host.throwException("Ljava/lang/NumberFormatException;", "Invalid integer or radix");
                return Value();
            }
            return Value::makeInt(static_cast<int32_t>(negative ? -number : number));
        });
    registry.registerMethod(kInteger + "->valueOf(Ljava/lang/String;)Ljava/lang/Integer;",
        [kInteger](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto number = host.callMethod(kInteger, "parseInt", "(Ljava/lang/String;I)I",
                                                {arg(args, 0), Value::makeInt(10)});
            if (host.callFailed()) return Value();
            auto* boxed = host.newObject(kInteger);
            boxed->setField("value", number);
            return Value::makeObject(boxed);
        });
    const std::string kByte = "Ljava/lang/Byte;";
    registry.registerMethod(kByte + "->decode(Ljava/lang/String;)Ljava/lang/Byte;",
        [kByte](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (arg(args, 0).isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "Byte.decode input");
                return Value();
            }
            const auto input = javaStringOf(arg(args, 0));
            const bool negative = !input.empty() && input.front() == '-';
            size_t start = !input.empty() && (negative || input.front() == '+') ? 1 : 0;
            int radix = 10;
            if (input.compare(start, 2, "0x") == 0 || input.compare(start, 2, "0X") == 0) {
                start += 2;
                radix = 16;
            } else if (input.compare(start, 1, "#") == 0) {
                ++start;
                radix = 16;
            } else if (input.size() > start + 1 && input[start] == '0') {
                ++start;
                radix = 8;
            }
            const auto end = input.data() + input.size();
            unsigned magnitude = 0;
            const auto result = std::from_chars(input.data() + start, end, magnitude, radix);
            if (result.ec != std::errc{} || result.ptr != end || magnitude > (negative ? 128u : 127u)) {
                host.throwException("Ljava/lang/NumberFormatException;", "Invalid signed byte");
                return Value();
            }
            const int value = static_cast<int>(magnitude);
            auto* boxed = host.newObject(kByte);
            boxed->setField("value", Value::makeInt(negative ? -value : value));
            return Value::makeObject(boxed);
        });
    registry.registerMethod(kByte + "->byteValue()B",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeInt(static_cast<int8_t>(boxedNumber(arg(args, 0)).asInt()));
        });
    registry.registerMethod(kByte + "->valueOf(B)Ljava/lang/Byte;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            return host.boxedByte(static_cast<int8_t>(arg(args, 0).asInt()));
        });

    registry.registerMethod(kInteger + "->valueOf(I)Ljava/lang/Integer;",
        [kInteger](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* boxed = host.newObject(kInteger);
            boxed->setField("value", Value::makeInt(arg(args, 0).asInt()));
            return Value::makeObject(boxed);
        });

    struct ParseEntry {
        const std::string* class_name;
        int kind;   // 0=int 1=long 2=double 3=bool
    };

    const ParseEntry entries[] = {
        {&kInteger, 0}, {&kLong, 1}, {&kDouble, 2}, {&kFloat, 2}, {&kBooleanClass, 3}};

    const auto numberFloatValue = [](InterpreterHost&, const std::vector<Value>& args,
                                     const std::string&, const std::string&) {
        return Value::makeFloat(boxedNumber(arg(args, 0)).asFloat());
    };
    for (const auto* owner : {"Ljava/lang/Number;", "Ljava/lang/Byte;", "Ljava/lang/Short;",
                              "Ljava/lang/Integer;", "Ljava/lang/Long;", "Ljava/lang/Float;",
                              "Ljava/lang/Double;"}) {
        registry.registerMethod(std::string(owner) + "->floatValue()F", numberFloatValue);
    }
    registry.registerMethod(kFloat + "->floatToIntBits(F)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const float number = arg(args, 0).asFloat();
            if (std::isnan(number)) return Value::makeInt(0x7fc00000);
            int32_t bits;
            std::memcpy(&bits, &number, sizeof(bits));
            return Value::makeInt(bits);
        });

    for (const auto& entry : entries) {
        registry.registerMethod(*entry.class_name, "parseInt", [entry](InterpreterHost&,
                                                                       const std::vector<Value>& args,
                                                                       const std::string&,
                                                                       const std::string&) {
            const std::string text = javaStringOf(arg(args, 0));
            switch (entry.kind) {
                case 1: return Value::makeLong(str::parseLong(text));
                case 2: return Value::makeDouble(str::parseDouble(text));
                default: return Value::makeInt(str::parseInt(text));
            }
        });

        registry.registerMethod(*entry.class_name, "parseLong", [](InterpreterHost&,
                                                                   const std::vector<Value>& args,
                                                                   const std::string&,
                                                                   const std::string&) {
            return Value::makeLong(str::parseLong(javaStringOf(arg(args, 0))));
        });

        registry.registerMethod(*entry.class_name, "parseDouble", [](InterpreterHost&,
                                                                     const std::vector<Value>& args,
                                                                     const std::string&,
                                                                     const std::string&) {
            return Value::makeDouble(str::parseDouble(javaStringOf(arg(args, 0))));
        });

        registry.registerMethod(*entry.class_name, "parseBoolean", [](InterpreterHost&,
                                                                      const std::vector<Value>& args,
                                                                      const std::string&,
                                                                      const std::string&) {
            return Value::makeBool(str::parseBool(javaStringOf(arg(args, 0))));
        });

        registry.registerMethod(*entry.class_name, "valueOf", [](InterpreterHost&,
                                                                 const std::vector<Value>& args,
                                                                 const std::string&,
                                                                 const std::string&) {
            return arg(args, 0);
        });

        registry.registerMethod(*entry.class_name, "intValue", [](InterpreterHost&,
                                                                  const std::vector<Value>& args,
                                                                  const std::string&,
                                                                  const std::string&) {
            return Value::makeInt(boxedNumber(arg(args, 0)).asInt());
        });

        registry.registerMethod(*entry.class_name, "longValue", [](InterpreterHost&,
                                                                   const std::vector<Value>& args,
                                                                   const std::string&,
                                                                   const std::string&) {
            return Value::makeLong(boxedNumber(arg(args, 0)).asLong());
        });

        registry.registerMethod(*entry.class_name, "doubleValue", [](InterpreterHost&,
                                                                     const std::vector<Value>& args,
                                                                     const std::string&,
                                                                     const std::string&) {
            return Value::makeDouble(boxedNumber(arg(args, 0)).asDouble());
        });

        registry.registerMethod(*entry.class_name, "toString", [](InterpreterHost&,
                                                                  const std::vector<Value>& args,
                                                                  const std::string&,
                                                                  const std::string&) {
            return Value::makeString(boxedNumber(arg(args, 0)).toString());
        });
    }

    for (const auto* kind : {&kInteger, &kLong}) {
        const auto compare = [type = *kind](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
            if (arg(args, 1).isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "compareTo argument");
                return Value();
            }
            if (const auto* other = object(args[1]); other && other->class_name != type) {
                host.throwException("Ljava/lang/ClassCastException;", "compareTo argument type");
                return Value();
            }
            const auto left = boxedNumber(args[0]).asLong(), right = boxedNumber(args[1]).asLong();
            return Value::makeInt((left > right) - (left < right));
        };
        registry.registerMethod(*kind + "->compareTo(" + *kind + ")I", compare);
        registry.registerMethod(*kind + "->compareTo(Ljava/lang/Object;)I", compare);
    }
    registry.registerMethod(kLong + "->valueOf(J)Ljava/lang/Long;",
        [kLong](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* boxed = host.newObject(kLong);
            boxed->setField("value", Value::makeLong(arg(args, 0).asLong()));
            return Value::makeObject(boxed);
        });

    registry.registerMethod(kCharacter + "->toUpperCase(C)C",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            Value result(ValueType::CHAR);
            result.data.c = str::upperCodeUnit(static_cast<char16_t>(arg(args, 0).asInt()));
            return result;
        });
    registry.registerMethod(kCharacter + "->isLetterOrDigit(C)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(str::isLetterOrDigit(static_cast<char16_t>(arg(args, 0).asInt())));
        });
    const auto numericValue = [](InterpreterHost&, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        struct Range { int32_t first, last, initial, stride; };
        static constexpr Range ranges[] = {
#include "java_numeric_ranges.inc"
        };
        const auto code = arg(args, 0).asInt();
        const auto it = std::lower_bound(std::begin(ranges), std::end(ranges), code,
            [](const Range& range, int32_t value) { return range.last < value; });
        if (it == std::end(ranges) || code < it->first) return Value::makeInt(-1);
        return Value::makeInt(it->initial + (code - it->first) * it->stride);
    };
    registry.registerMethod(kCharacter + "->getNumericValue(C)I", numericValue);
    registry.registerMethod(kCharacter + "->getNumericValue(I)I", numericValue);
    registry.registerMethod(kCharacter + "->digit(CI)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int c = static_cast<uint16_t>(arg(args, 0).asInt());
            const int radix = arg(args, 1).asInt();
            if (radix < 2 || radix > 36) return Value::makeInt(-1);
            for (const int a : {0x0041, 0x0061, 0xff21, 0xff41}) {
                if (c >= a && c < a + 26) {
                    const int digit = c - a + 10;
                    return Value::makeInt(digit < radix ? digit : -1);
                }
            }
            // First character of each Unicode Decimal_Number run in the BMP.
            static constexpr int zeros[] = {
                0x0030, 0x0660, 0x06f0, 0x07c0, 0x0966, 0x09e6, 0x0a66, 0x0ae6,
                0x0b66, 0x0be6, 0x0c66, 0x0ce6, 0x0d66, 0x0de6, 0x0e50, 0x0ed0,
                0x0f20, 0x1040, 0x1090, 0x17e0, 0x1810, 0x1946, 0x19d0, 0x1a80,
                0x1a90, 0x1b50, 0x1bb0, 0x1c40, 0x1c50, 0xa620, 0xa8d0, 0xa900,
                0xa9d0, 0xa9f0, 0xaa50, 0xabf0, 0xff10
            };
            for (const int zero : zeros) {
                if (c >= zero && c < zero + 10) {
                    const int digit = c - zero;
                    return Value::makeInt(digit < radix ? digit : -1);
                }
            }
            return Value::makeInt(-1);
        });
    // forDigit 是 digit 的逆运算：0-9 映射到 '0'-'9'，10-35 映射到 'a'-'z'；
    // radix 越界或 digit 不在基数内时按 Java 契约返回 '\0'（char 在本解释器里以 INT 承载）。
    registry.registerMethod(kCharacter + "->forDigit(II)C",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int digit = arg(args, 0).asInt();
            const int radix = arg(args, 1).asInt();
            if (radix < 2 || radix > 36 || digit < 0 || digit >= radix) {
                return Value::makeInt(0);
            }
            return Value::makeInt(digit < 10 ? ('0' + digit) : ('a' + digit - 10));
        });
    registry.registerMethod(kCharacter + "->valueOf(C)Ljava/lang/Character;",
        [kCharacter](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* result = host.newObject(kCharacter);
            Value value(ValueType::CHAR);
            value.data.c = static_cast<uint16_t>(arg(args, 0).asInt());
            result->setField("value", value);
            return Value::makeObject(result);
        });
    registry.registerMethod(kCharacter + "->charValue()C",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return boxedNumber(arg(args, 0));
        });
    registry.registerMethod(kCharacter + "->charCount(I)I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeInt(arg(args, 0).asInt() >= 0x10000 ? 2 : 1);
        });
    // Character.toChars：码点转 UTF-16 code unit 数组。增补平面（>=0x10000）产出代理对，
    // 其余单 unit。写的是 CHAR 数组的 elements 后端（CHAR 不是 BYTE，用 set）。
    registry.registerMethod(kCharacter + "->toChars(I)[C",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int32_t code_point = arg(args, 0).asInt();
            if (code_point < 0 || code_point > 0x10ffff) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Character.toChars range");
                return Value();
            }
            const auto count = code_point >= 0x10000 ? 2 : 1;
            auto* units = host.newArray(ValueType::CHAR, static_cast<size_t>(count));
            if (count == 2) {
                const int32_t v = code_point - 0x10000;
                units->set(0, Value::makeInt(0xd800 + (v >> 10)));
                units->set(1, Value::makeInt(0xdc00 + (v & 0x3ff)));
            } else {
                units->set(0, Value::makeInt(code_point));
            }
            return Value::makeArray(units);
        });
    registry.registerMethod(kCharacter + "->toChars(I[CI)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const int32_t code_point = arg(args, 0).asInt();
            auto* dst = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            const int32_t offset = arg(args, 2).asInt();
            if (code_point < 0 || code_point > 0x10ffff) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Character.toChars range");
                return Value();
            }
            if (!dst || dst->element_type != ValueType::CHAR) {
                host.throwException("Ljava/lang/NullPointerException;", "Character.toChars dst");
                return Value();
            }
            const int32_t count = code_point >= 0x10000 ? 2 : 1;
            if (offset < 0 || static_cast<size_t>(offset + count) > dst->length()) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Character.toChars offset");
                return Value();
            }
            if (count == 2) {
                const int32_t v = code_point - 0x10000;
                dst->set(static_cast<size_t>(offset), Value::makeInt(0xd800 + (v >> 10)));
                dst->set(static_cast<size_t>(offset + 1), Value::makeInt(0xdc00 + (v & 0x3ff)));
            } else {
                dst->set(static_cast<size_t>(offset), Value::makeInt(code_point));
            }
            return Value::makeInt(count);
        });
    registry.registerMethod(kCharacter, "isDigit", [](InterpreterHost&, const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        const char c = (value.type == ValueType::CHAR)
                           ? static_cast<char>(value.data.c)
                           : static_cast<char>(value.asInt());
        return Value::makeBool(c >= '0' && c <= '9');
    });

    registry.registerMethod(kCharacter, "isLetter", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        const char c = (value.type == ValueType::CHAR)
                           ? static_cast<char>(value.data.c)
                           : static_cast<char>(value.asInt());
        return Value::makeBool((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
    });

    registry.registerMethod(kCharacter, "isWhitespace", [](InterpreterHost&,
                                                           const std::vector<Value>& args,
                                                           const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        const char c = (value.type == ValueType::CHAR)
                           ? static_cast<char>(value.data.c)
                           : static_cast<char>(value.asInt());
        return Value::makeBool(c == ' ' || c == '\t' || c == '\n' || c == '\r');
    });

    registry.registerMethod(kCharacter, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        const auto character = boxedNumber(value);
        if (character.type == ValueType::CHAR) {
            return Value::makeString(str::utf16ToUtf8(std::u16string(1, character.data.c)));
        }
        return Value::makeString(value.toString());
    });
}

} // namespace tvbox
