#include <typeinfo>
#include "runtime/java_object.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <thread>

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
    locale.setField("languageTag", Value::makeString(tag));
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
constexpr char kFileOutputStream[] = "Ljava/io/FileOutputStream;";
constexpr char kInputStreamReader[] = "Ljava/io/InputStreamReader;";
constexpr char kBufferedReader[] = "Ljava/io/BufferedReader;";
constexpr char kSQLiteDatabase[] = "Landroid/database/sqlite/SQLiteDatabase;";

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

class JavaFileOutputStream final : public JavaObject {
public:
    JavaFileOutputStream() : JavaObject(kFileOutputStream) {}
    std::string path;
    std::string bytes;
    bool closed = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaFileOutputStream);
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

NumberKind kindOf(const Value& value) {
    switch (value.type) {
        case ValueType::LONG: return NumberKind::Long;
        case ValueType::FLOAT: return NumberKind::Float;
        case ValueType::DOUBLE: return NumberKind::Double;
        default: return NumberKind::Int;
    }
}

} // namespace

bool createReader(InterpreterHost& host, const std::string& type, Value& result) {
    if (type == kStringReader) {
        result = Value::makeObject(host.heap().create<StringReader>());
    } else if (type == kFileInputStream) {
        result = Value::makeObject(host.heap().create<JavaFileInputStream>());
    } else if (type == kFileOutputStream) {
        result = Value::makeObject(host.heap().create<JavaFileOutputStream>());
    } else if (type == kSQLiteDatabase) {
        result = Value::makeObject(host.newObject(type));
    } else if (type == kInputStreamReader || type == kBufferedReader) {
        result = Value::makeObject(host.heap().create<JavaTextReader>(type));
    } else if (type == "Ljava/util/concurrent/locks/ReentrantLock;") {
        result = Value::makeObject(host.heap().create<JavaReentrantLock>());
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
    for (const auto& [name, bit] : {std::pair{"isStatic", 0x0008}, std::pair{"isAbstract", 0x0400}}) {
        registry.registerMethod(std::string("Ljava/lang/reflect/Modifier;->") + name + "(I)Z",
            [bit](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeBool((arg(args, 0).asInt() & bit) != 0);
            });
    }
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
    for (const auto* method : {"getLanguage", "getCountry", "getVariant", "toLanguageTag", "toString"}) {
        registry.registerMethod(kLocale, method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&,
               const std::string& name) {
                auto* locale = object(arg(args, 0));
                if (locale == nullptr) return Value::makeString("");
                const std::string field = name == "toLanguageTag" ? "languageTag" : name;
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
    registry.registerMethod("Ljava/io/Writer;->write(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& input = arg(args, 1);
            if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "Writer string");
                return Value();
            }
            const auto length = static_cast<int32_t>(str::utf8ToUtf16(javaStringOf(input)).size());
            return host.callMethod(object(args[0])->class_name, "write", "(Ljava/lang/String;II)V",
                                   {args[0], input, Value::makeInt(0), Value::makeInt(length)});
        });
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

    const auto outputStreamInit = [](InterpreterHost& host, const std::vector<Value>& args,
                                     const std::string&, const std::string&) {
        auto* stream = dynamic_cast<JavaFileOutputStream*>(object(arg(args, 0)));
        auto* file = object(arg(args, 1));
        if (stream == nullptr || arg(args, 1).isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "FileOutputStream path");
            return Value();
        }
        stream->path = file != nullptr && file->class_name == "Ljava/io/File;"
                           ? javaStringOf(file->getField("path"))
                           : javaStringOf(arg(args, 1));
        if (stream->path.empty()) {
            host.throwException("Ljava/io/FileNotFoundException;", "Empty output file path");
            return Value();
        }

        const bool append = args.size() > 2 && arg(args, 2).asBool();
        if (append && fsutil::exists(stream->path)) {
            if (!fsutil::readFile(stream->path, stream->bytes)) {
                host.throwException("Ljava/io/IOException;", "Unable to read output file for append");
                return Value();
            }
        } else if (!fsutil::writeFile(stream->path, "")) {
            host.throwException("Ljava/io/FileNotFoundException;", "Unable to open output file");
            return Value();
        }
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
        if (stream->closed) {
            host.throwException("Ljava/io/IOException;", "Output stream is closed");
            return Value();
        }
        if (arg(args, 1).type == ValueType::INT) {
            stream->bytes.push_back(static_cast<char>(arg(args, 1).asInt() & 0xff));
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
        stream->bytes.reserve(stream->bytes.size() + static_cast<size_t>(length));
        for (int32_t index = 0; index < length; ++index) {
            stream->bytes.push_back(static_cast<char>(array->get(static_cast<size_t>(offset + index)).asInt() & 0xff));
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
        if (stream->closed) return Value();
        if (!fsutil::writeFile(stream->path, stream->bytes)) {
            host.throwException("Ljava/io/IOException;", "Unable to write output file");
            return Value();
        }
        if (method == "close") stream->closed = true;
        return Value();
    };
    for (const auto* owner : {kFileOutputStream, "Ljava/io/OutputStream;"}) {
        registry.registerMethod(owner, "flush", outputFinish);
        registry.registerMethod(owner, "close", outputFinish);
    }

    registry.registerMethod("Ljava/lang/Runtime;->getRuntime()Ljava/lang/Runtime;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            auto* runtime = host.newObject("Ljava/lang/Runtime;");
            return Value::makeObject(runtime);
        });
    registry.registerMethod("Ljava/lang/Runtime;->exec(Ljava/lang/String;)Ljava/lang/Process;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto command = javaStringOf(arg(args, 1));
            if (command.rfind("chmod ", 0) != 0) {
                host.throwException("Ljava/io/IOException;", "Runtime.exec is unsupported on Windows");
                return Value();
            }
            auto* process = host.newObject("Ljava/lang/Process;");
            if (process == nullptr) return Value();
            process->setField("exitValue", Value::makeInt(0));
            return Value::makeObject(process);
        });
    for (const auto* method : {"waitFor", "exitValue"}) {
        registry.registerMethod("Ljava/lang/Process;", method,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&,
               const std::string&) {
                return object(arg(args, 0))->getField("exitValue");
            });
    }
    registry.registerMethod("Ljava/lang/Process;", "destroy",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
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

    registry.registerMethod(kByteStream, "<init>", [](InterpreterHost& host,
                                                      const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        if (self != nullptr) {
            self->setField("buf", Value::makeObject(host.newArray(ValueType::BYTE, 0)));
        }
        return Value();
    });
    registry.registerMethod(kByteStream + "->write(I)V", [](InterpreterHost&,
                                                           const std::vector<Value>& args,
                                                           const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = self == nullptr ? nullptr : static_cast<JavaArray*>(self->getField("buf").asObject());
        if (buffer != nullptr) buffer->elements.push_back(Value::makeInt(arg(args, 1).asInt() & 0xff));
        return Value();
    });
    registry.registerMethod(kByteStream, "toByteArray", [](InterpreterHost& host,
                                                          const std::vector<Value>& args,
                                                          const std::string&, const std::string&) {
        auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* buffer = self == nullptr ? nullptr : static_cast<JavaArray*>(self->getField("buf").asObject());
        JavaArray* result = host.newArray(ValueType::BYTE, 0);
        result->class_name = "[B";
        if (buffer != nullptr) result->elements = buffer->elements;
        return Value::makeObject(result);
    });

    for (const char* type : {"Ljava/lang/Throwable;", "Ljava/lang/Exception;", "Ljava/lang/RuntimeException;",
                             "Ljava/lang/IllegalStateException;", "Ljava/lang/IllegalArgumentException;",
                             "Ljava/lang/SecurityException;", "Ljava/net/UnknownHostException;"}) {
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
    registry.registerMethod("Ljava/lang/Throwable;->getCause()Ljava/lang/Throwable;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = static_cast<JavaObject*>(arg(args, 0).asObject());
            return self ? self->getField("cause") : Value::makeObject(nullptr);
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
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });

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

    registry.registerMethod(kSystem, "getProperty", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        const std::string key = javaStringOf(arg(args, 0));
        if (key == "line.separator") return Value::makeString("\n");
        if (key == "file.separator") return Value::makeString("\\");
        if (key == "user.dir") return Value::makeString(fsutil::executableDirectory());
        if (key == "java.version") return Value::makeString("1.8.0");
        if (key == "os.name") return Value::makeString("Windows");
        return Value::makeString(args.size() > 1 ? javaStringOf(arg(args, 1)) : std::string());
    });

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
            for (int32_t i = 0; i < length; ++i) {
                const size_t from = static_cast<size_t>(source_pos + i);
                const size_t to = static_cast<size_t>(target_pos + i);
                if (from >= source->elements.size() || to >= target->elements.size()) break;
                target->elements[to] = source->elements[from];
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
