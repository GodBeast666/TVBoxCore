#include "runtime/java_string.h"

#include <algorithm>
#include <cstdio>
#include <iomanip>
#include <iterator>
#include <limits>
#include <locale>
#include <regex>
#include <sstream>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef VOID
#endif

#include "runtime/java_charset.h"
#include "runtime/java_regex.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

std::string text(const Value& value) {
    return javaStringOf(value);
}

const std::u16string& textUnits(const Value& value, std::u16string& scratch) {
    if (value.type == ValueType::STRING) return value.stringUnits(scratch);
    scratch = str::utf8ToUtf16(text(value));
    return scratch;
}

Value makeText(const std::string& value) {
    return Value::makeString(value);
}

Value stringValueOfObject(InterpreterHost& host, const Value& value) {
    if (value.isNull() || (value.type == ValueType::INT && value.asInt() == 0)) return makeText("null");
    if (value.type == ValueType::STRING) return value;
    if (const auto* object = static_cast<const JavaObject*>(value.asObject())) {
        const auto& type = object->class_name;
        if (const auto* to_string = BuiltinRegistry::instance().find(type, "toString", "()Ljava/lang/String;")) {
            return (*to_string)(host, {value}, type, "toString");
        }
    }
    return makeText(javaStringOf(value));
}

std::string decodeUtf8Bytes(std::string bytes) {
    if (str::isValidUtf8(bytes)) return bytes;
#ifdef _WIN32
    const int input_size = static_cast<int>(bytes.size());
    const int length = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), input_size, nullptr, 0);
    if (length > 0) {
        std::wstring wide(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, bytes.data(), input_size, wide.data(), length);
        return str::utf16ToUtf8(std::u16string(wide.begin(), wide.end()));
    }
#endif
    return str::utf16ToUtf8(str::utf8ToUtf16(bytes));
}

std::string charsetName(const Value& encoding) {
    const auto* object = static_cast<JavaObject*>(encoding.asObject());
    return object && object->class_name == "Ljava/nio/charset/Charset;"
        ? text(object->getField("name")) : text(encoding);
}

// String constructors and ByteArrayOutputStream share the Android charset rules.
std::string decodeBytes(InterpreterHost& host, const Value& source, const Value* encoding) {
    const auto* bytes = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(source.asObject()));
    if (!bytes || (encoding && encoding->isNull())) {
        host.throwException("Ljava/lang/NullPointerException;", "String bytes or charset");
        return {};
    }
    std::string input;
    input.reserve(bytes->length());
    for (const auto byte : bytes->bytes) {
        input.push_back(static_cast<char>(byte));
    }
    auto decoded = decodeJavaText(std::move(input), encoding ? charsetName(*encoding) : "utf-8");
    if (decoded) return std::move(*decoded);
    host.throwException("Ljava/io/UnsupportedEncodingException;", "String charset");
    return {};
}

#ifdef _WIN32
UINT chineseCodePage(const std::string& charset) {
    if (charset == "gbk" || charset == "cp936") return 936;
    if (charset == "gb2312" || charset == "gb_2312-80") return 20936;
    return 0;
}
#endif

} // namespace

std::optional<std::string> encodeJavaText(const std::string& utf8, const std::string& name) {
    const auto charset = str::toLower(name);
    if (charset == "utf-8" || charset == "utf8") return utf8;
    const auto units = str::utf8ToUtf16(utf8);
    std::string out;
#ifdef _WIN32
    if (const UINT cp = chineseCodePage(charset)) {
        if (units.empty()) return out;
        if (units.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return std::nullopt;
        const std::wstring wide(units.begin(), units.end());
        const auto convert = [&](char* dest, int capacity) {
            return WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()),
                                       dest, capacity, "?", nullptr);
        };
        const int size = convert(nullptr, 0);
        if (!size) return std::nullopt;
        out.resize(size);
        if (convert(out.data(), size) != size) return std::nullopt;
        return out;
    }
#endif
    const bool ascii = charset == "us-ascii" || charset == "ascii";
    if (ascii || charset == "iso-8859-1" || charset == "latin1") {
        for (size_t i = 0; i < units.size(); ++i) {
            const auto u = units[i];
            out.push_back(u <= (ascii ? 127 : 255) ? static_cast<char>(u) : '?');
            if (u >= 0xd800 && u <= 0xdbff && i + 1 < units.size() &&
                units[i + 1] >= 0xdc00 && units[i + 1] <= 0xdfff) ++i;
        }
        return out;
    }
    if (charset == "utf-16" || charset == "utf-16be" || charset == "utf-16le") {
        const bool little = charset == "utf-16le";
        if (charset == "utf-16" && !units.empty()) out = "\xfe\xff";
        for (const auto unit : units) {
            out.push_back(static_cast<char>(little ? unit : unit >> 8));
            out.push_back(static_cast<char>(little ? unit >> 8 : unit));
        }
        return out;
    }
    return std::nullopt;
}

std::optional<std::string> decodeJavaText(std::string input, const std::string& name) {
    const auto charset = str::toLower(name);
#ifdef _WIN32
    if (const UINT cp = chineseCodePage(charset)) {
        if (input.empty()) return input;
        if (input.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return std::nullopt;
        const auto size = static_cast<int>(input.size());
        const int count = MultiByteToWideChar(cp, 0, input.data(), size, nullptr, 0);
        if (!count) return std::nullopt;
        std::wstring wide(count, L'\0');
        if (MultiByteToWideChar(cp, 0, input.data(), size, wide.data(), count) != count) return std::nullopt;
        return str::utf16ToUtf8(std::u16string(wide.begin(), wide.end()));
    }
#endif
    if (charset == "utf-8" || charset == "utf8") {
        return decodeUtf8Bytes(std::move(input));
    } else if (charset == "us-ascii" || charset == "ascii" || charset == "iso-8859-1" || charset == "latin1") {
        const bool ascii = charset == "us-ascii" || charset == "ascii";
        std::u16string units;
        units.reserve(input.size());
        for (const unsigned char byte : input) units.push_back(ascii && byte > 127 ? 0xfffd : byte);
        return str::utf16ToUtf8(units);
    } else if (charset == "utf-16" || charset == "utf-16be" || charset == "utf-16le") {
        const bool bom_aware = charset == "utf-16" && input.size() >= 2;
        const bool little_bom = bom_aware && input.compare(0, 2, "\xff\xfe") == 0;
        const bool big_bom = bom_aware && input.compare(0, 2, "\xfe\xff") == 0;
        const bool little_endian = charset == "utf-16le" || little_bom;
        std::u16string units;
        size_t i = little_bom || big_bom ? 2 : 0;
        for (; i + 1 < input.size(); i += 2) {
            const auto high = static_cast<unsigned char>(input[i + (little_endian ? 1 : 0)]);
            const auto low = static_cast<unsigned char>(input[i + (little_endian ? 0 : 1)]);
            units.push_back(static_cast<char16_t>((high << 8) | low));
        }
        if (i < input.size()) units.push_back(0xfffd);
        return str::utf16ToUtf8(units);
    }
    return std::nullopt;
}

namespace {

// 返回 UTF-16 下标对应的字节偏移
size_t byteOffsetOfUtf16(const std::string& source, int32_t index) {
    if (index <= 0) return 0;

    size_t offset = 0;
    int32_t count = 0;
    const int32_t total = static_cast<int32_t>(str::utf16Length(source));

    while (offset < source.size() && count < index && count < total) {
        const unsigned char lead = static_cast<unsigned char>(source[offset]);
        size_t step = 1;
        if ((lead & 0x80) == 0) step = 1;
        else if ((lead & 0xE0) == 0xC0) step = 2;
        else if ((lead & 0xF0) == 0xE0) step = 3;
        else if ((lead & 0xF8) == 0xF0) step = 4;

        // 4 字节 UTF-8 对应两个 UTF-16 单元，此处按一个码点推进即可
        offset += step;
        ++count;
    }
    return offset;
}

namespace {

// Parses one java.util.Formatter specifier at format[marker] == '%', matching
// %([1-9][0-9]*\$)?([-+ 0<]*)([1-9][0-9]*)?(\.[0-9]+)?([a-zA-Z%]) anchored at marker.
// No alternative split of the pattern can match once the greedy parse fails.
struct FormatSpec {
    size_t length = 0;
    bool has_index = false;
    std::string index;
    std::string flags;
    bool has_width = false;
    std::string width;
    bool has_precision = false;
    std::string precision;
    char conversion = 0;
};

// str::parseInt for the digit runs captured by parseFormatSpec; short runs skip the stoll path.
int32_t formatNumber(const std::string& digits, int32_t fallback) {
    if (digits.empty() || digits.size() > 9) return str::parseInt(digits, fallback);
    int32_t value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') break;
        value = value * 10 + (c - '0');
    }
    return value;
}

bool parseFormatSpec(const std::string& format, size_t marker, FormatSpec& spec) {
    const size_t size = format.size();
    const auto digit = [&](size_t at) { return at < size && format[at] >= '0' && format[at] <= '9'; };
    const auto nonzero = [&](size_t at) { return at < size && format[at] >= '1' && format[at] <= '9'; };
    size_t at = marker + 1;
    if (nonzero(at)) {
        size_t end = at + 1;
        while (digit(end)) ++end;
        if (end < size && format[end] == '$') {
            spec.has_index = true;
            spec.index.assign(format, at, end + 1 - at);
            at = end + 1;
        }
    }
    const size_t flags = at;
    while (at < size && (format[at] == '-' || format[at] == '+' || format[at] == ' ' ||
                         format[at] == '0' || format[at] == '<')) ++at;
    spec.flags.assign(format, flags, at - flags);
    if (nonzero(at)) {
        const size_t width = at;
        while (digit(at)) ++at;
        spec.has_width = true;
        spec.width.assign(format, width, at - width);
    }
    if (at < size && format[at] == '.' && digit(at + 1)) {
        const size_t precision = ++at;
        while (digit(at)) ++at;
        spec.has_precision = true;
        spec.precision.assign(format, precision, at - precision);
    }
    if (at >= size) return false;
    const char conversion = format[at];
    if (!((conversion >= 'a' && conversion <= 'z') || (conversion >= 'A' && conversion <= 'Z') || conversion == '%')) {
        return false;
    }
    spec.conversion = conversion;
    spec.length = at + 1 - marker;
    return true;
}

} // namespace

Value formatString(InterpreterHost& host, const Value& pattern, const Value& values) {
    if (pattern.isNull()) {
        host.throwException("Ljava/lang/NullPointerException;", "String.format pattern");
        return Value();
    }
    const auto* array = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(values.asObject()));
    std::string converted_pattern;
    if (pattern.type != ValueType::STRING) converted_pattern = text(pattern);
    const std::string& format = pattern.type == ValueType::STRING ? pattern.stringValue() : converted_pattern;
    std::string output;
    size_t cursor = 0;
    size_t next_argument = 0;
    size_t previous = 0;
    bool has_previous = false;
    for (auto marker = format.find('%'); marker != std::string::npos; marker = format.find('%', cursor)) {
        output.append(format, cursor, marker - cursor);
        FormatSpec spec;
        if (!parseFormatSpec(format, marker, spec)) {
            host.throwException("Ljava/util/UnknownFormatConversionException;", "String.format conversion");
            return Value();
        }
        cursor = marker + spec.length;
        const auto& flags = spec.flags;
        const auto width = spec.has_width ? formatNumber(spec.width, -1) : 0;
        const auto precision = spec.has_precision ? formatNumber(spec.precision, -1) : 6;
        if (width < 0 || width > 65536 || precision < 0 || precision > 65536) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "String.format width or precision");
            return Value();
        }
        const char conversion = spec.conversion;
        if (conversion == '%' || conversion == 'n') {
            if (conversion == 'n') {
#if defined(_WIN32)
                output += "\r\n";
#else
                output.push_back('\n');
#endif
            } else {
                const std::string padding(width > 1 ? static_cast<size_t>(width - 1) : 0, ' ');
                output += flags.find('-') != std::string::npos ? "%" + padding : padding + "%";
            }
            continue;
        }

        size_t argument = 0;
        if (flags.find('<') != std::string::npos && has_previous) argument = previous;
        else if (spec.has_index) argument = static_cast<size_t>(formatNumber(spec.index, 0)) - 1;
        else argument = next_argument++;
        if ((flags.find('<') != std::string::npos && !has_previous) || (array && argument >= array->length())) {
            host.throwException("Ljava/util/MissingFormatArgumentException;", "String.format argument");
            return Value();
        }
        previous = argument;
        has_previous = true;
        const auto value = array ? array->get(argument) : Value::makeObject(nullptr);
        const auto* object = static_cast<JavaObject*>(value.asObject());
        Value unboxed = value;
        if (object != nullptr && str::startsWith(object->class_name, "Ljava/lang/")) {
            const auto boxed = object->fields.find("value");
            if (boxed != object->fields.end()) unboxed = boxed->second;
        }
        const char letter = static_cast<char>(conversion >= 'A' && conversion <= 'Z' ? conversion + 'a' - 'A' : conversion);
        std::string field;
        if (value.isNull() || value.type == ValueType::VOID) {
            field = letter == 'b' ? "false" : "null";
        } else if (letter == 's') {
            field = unboxed.type == ValueType::CHAR
                ? str::utf16ToUtf8(std::u16string(1, unboxed.data.c)) : text(unboxed);
        } else if (letter == 'b') {
            field = unboxed.type != ValueType::BOOLEAN || unboxed.asBool() ? "true" : "false";
        } else if ((letter == 'd' || letter == 'x' || letter == 'o') && unboxed.isNumeric() &&
                   unboxed.type != ValueType::FLOAT && unboxed.type != ValueType::DOUBLE &&
                   unboxed.type != ValueType::CHAR) {
            // Same digits as the classic-locale stream path, without constructing a stream.
            if (letter == 'd') {
                const int64_t number = unboxed.asLong();
                field = std::to_string(number);
                if (number >= 0 && flags.find('+') != std::string::npos) field.insert(field.begin(), '+');
                if (!field.empty() && field.front() != '-' && field.front() != '+' &&
                    flags.find(' ') != std::string::npos) field.insert(field.begin(), ' ');
            } else {
                uint64_t bits = 0;
                if (unboxed.type == ValueType::BYTE || (object && object->class_name == "Ljava/lang/Byte;")) {
                    bits = static_cast<uint8_t>(unboxed.asInt());
                } else if (unboxed.type == ValueType::SHORT || (object && object->class_name == "Ljava/lang/Short;")) {
                    bits = static_cast<uint16_t>(unboxed.asInt());
                } else if (unboxed.type == ValueType::LONG) {
                    bits = static_cast<uint64_t>(unboxed.asLong());
                } else {
                    bits = static_cast<uint32_t>(unboxed.asInt());
                }
                const unsigned base = letter == 'x' ? 16 : 8;
                char digits[24];
                size_t used = 0;
                do {
                    digits[used++] = "0123456789abcdef"[bits % base];
                    bits /= base;
                } while (bits != 0);
                field.assign(std::make_reverse_iterator(digits + used), std::make_reverse_iterator(digits));
            }
        } else {
            std::ostringstream number;
            number.imbue(std::locale::classic());
            if (flags.find('+') != std::string::npos) number << std::showpos;
            if ((letter == 'f' || letter == 'e' || letter == 'g') &&
                (unboxed.type == ValueType::FLOAT || unboxed.type == ValueType::DOUBLE)) {
                if (letter == 'f') number << std::fixed;
                if (letter == 'e') number << std::scientific;
                number << std::setprecision(precision) << unboxed.asDouble();
            } else if ((letter == 'd' || letter == 'x' || letter == 'o') && unboxed.isNumeric() &&
                       unboxed.type != ValueType::FLOAT && unboxed.type != ValueType::DOUBLE &&
                       unboxed.type != ValueType::CHAR) {
                if (letter == 'd') number << unboxed.asLong();
                else {
                    number << (letter == 'x' ? std::hex : std::oct);
                    if (unboxed.type == ValueType::BYTE || (object && object->class_name == "Ljava/lang/Byte;")) {
                        number << static_cast<unsigned int>(static_cast<uint8_t>(unboxed.asInt()));
                    } else if (unboxed.type == ValueType::SHORT || (object && object->class_name == "Ljava/lang/Short;")) {
                        number << static_cast<unsigned int>(static_cast<uint16_t>(unboxed.asInt()));
                    } else if (unboxed.type == ValueType::LONG) {
                        number << static_cast<uint64_t>(unboxed.asLong());
                    } else {
                        number << static_cast<uint32_t>(unboxed.asInt());
                    }
                }
            } else {
                TVBOX_LOGD("string", "String.format rejected conversion %%%s for %s (value type %d)",
                           format.substr(marker, spec.length).c_str(), object == nullptr ? "null" : object->class_name.c_str(),
                           static_cast<int>(unboxed.type));
                host.throwException("Ljava/util/IllegalFormatConversionException;",
                    "String.format conversion %" + format.substr(marker, spec.length) +
                    " does not accept " + (object == nullptr ? std::string("null") : object->class_name) +
                    " value_type=" + std::to_string(static_cast<int>(unboxed.type)));
                return Value();
            }
            field = number.str();
            if (letter == 'd' && !field.empty() && field.front() != '-' && field.front() != '+' &&
                flags.find(' ') != std::string::npos) field.insert(field.begin(), ' ');
        }
        if (letter == 's' && spec.has_precision) field = str::utf8Substr(field, 0, precision);
        if (letter != conversion) field = str::toUpper(field);
        const auto length = str::utf16Length(field);
        if (length < static_cast<size_t>(width)) {
            const auto padding = static_cast<size_t>(width) - length;
            if (flags.find('-') != std::string::npos) field.append(padding, ' ');
            else if (flags.find('0') != std::string::npos && !value.isNull() && letter != 's' && letter != 'b') {
                const bool sign = !field.empty() && (field.front() == '-' || field.front() == '+' || field.front() == ' ');
                field.insert(sign ? 1 : 0, padding, '0');
            } else field.insert(0, padding, ' ');
        }
        output += field;
    }
    output.append(format, cursor, std::string::npos);
    return Value::makeString(std::move(output));
}

} // namespace

std::string javaStringOf(const Value& value) {
    switch (value.type) {
        case ValueType::STRING:
            return value.stringValue();
        case ValueType::VOID:
            return std::string();
        case ValueType::OBJECT:
        case ValueType::ARRAY: {
            auto* object = static_cast<JavaObject*>(value.asObject());
            if (object == nullptr) return std::string();
            if (object->class_name == "Ljava/lang/Integer;" && object->hasField("value")) {
                return std::to_string(object->getField("value").asInt());
            }
            return object->toString();
        }
        default:
            return value.toString();
    }
}

void registerStringBuiltins(BuiltinRegistry& registry) {
    const std::string kString = "Ljava/lang/String;";
    const std::string kBuilder = "Ljava/lang/StringBuilder;";
    const std::string kBuffer = "Ljava/lang/StringBuffer;";

    registry.registerMethod("Landroid/text/TextUtils;->join(Ljava/lang/CharSequence;Ljava/lang/Iterable;)Ljava/lang/String;",
                            [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* items = dynamic_cast<JavaList*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (items == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "join requires an iterable");
            return Value();
        }
        std::vector<std::string> parts;
        for (const auto& item : items->items) {
            auto* entry = static_cast<JavaObject*>(item.asObject());
            if (entry != nullptr && entry->class_name == "Lokhttp3/Cookie;") {
                parts.push_back(javaStringOf(entry->getField("toString")));
            } else {
                parts.push_back(item.isNull() ? "null" : javaStringOf(item));
            }
        }
        return Value::makeString(str::join(parts, javaStringOf(arg(args, 0))));
    });
    registry.registerMethod("Landroid/text/TextUtils;->join(Ljava/lang/CharSequence;[Ljava/lang/Object;)Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* items = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            if (!items) {
                host.throwException("Ljava/lang/NullPointerException;", "join requires an array");
                return Value();
            }
            const auto& delimiter = arg(args, 0);
            std::vector<std::string> parts;
            parts.reserve(items->length());
            for (const auto& item : items->elements) {
                parts.push_back(item.isNull() || item.type == ValueType::VOID ? "null" : javaStringOf(item));
            }
            return Value::makeString(str::join(parts, delimiter.isNull() ? "null" : javaStringOf(delimiter)));
        });

    // ---------------- String ----------------

    registry.registerMethod(kString + "->intern()Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            return host.internString(arg(args, 0));
        });

    registry.registerMethod(kString + "->toString()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return arg(args, 0);
        });

    const auto format = [](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string&) {
        const size_t offset = args.size() == 3 ? 1 : 0;
        return formatString(host, arg(args, offset), arg(args, offset + 1));
    };
    registry.registerMethod(kString + "->format(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;", format);
    registry.registerMethod(kString + "->format(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;", format);

    registry.registerMethod(kString, "length", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        std::u16string scratch;
        return Value::makeInt(static_cast<int32_t>(textUnits(arg(args, 0), scratch).size()));
    });

    registry.registerMethod(kString, "isEmpty", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        const auto& value = arg(args, 0);
        return Value::makeBool(value.type == ValueType::STRING ? value.stringValue().empty() : text(value).empty());
    });

    const auto charAt = [](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        std::u16string scratch;
        const auto& units = textUnits(arg(args, 0), scratch);
        const int32_t index = arg(args, 1).asInt();
        if (index < 0 || static_cast<size_t>(index) >= units.size()) {
            host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "String.charAt index");
            return Value();
        }
        Value value(ValueType::CHAR);
        value.data.c = units[static_cast<size_t>(index)];
        return value;
    };
    registry.registerMethod(kString + "->charAt(I)C", charAt);
    registry.registerMethod(kBuilder + "->charAt(I)C", charAt);
    registry.registerMethod(kBuffer + "->charAt(I)C", charAt);

    registry.registerMethod(kString + "->codePointAt(I)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            std::u16string scratch;
            const auto& units = textUnits(arg(args, 0), scratch);
            const auto index = arg(args, 1).asInt();
            if (index < 0 || static_cast<size_t>(index) >= units.size()) {
                host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "String.codePointAt index");
                return Value();
            }
            const size_t offset = static_cast<size_t>(index);
            const uint32_t first = units[offset];
            if (first >= 0xd800 && first <= 0xdbff && offset + 1 < units.size()) {
                const uint32_t second = units[offset + 1];
                if (second >= 0xdc00 && second <= 0xdfff) {
                    return Value::makeInt(0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00));
                }
            }
            return Value::makeInt(first);
        });

    const auto regionMatches = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        const bool ignore_case = args.size() == 6 && arg(args, 1).asBool();
        const size_t offset = args.size() == 6 ? 1 : 0;
        const int64_t left_start = arg(args, offset + 1).asInt();
        const auto& other = arg(args, offset + 2);
        const int64_t right_start = arg(args, offset + 3).asInt();
        const int64_t length = arg(args, offset + 4).asInt();
        if (other.isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "String.regionMatches other");
            return Value();
        }
        std::u16string left_scratch, right_scratch;
        const auto& left = textUnits(arg(args, 0), left_scratch);
        const auto& right = textUnits(other, right_scratch);
        if (left_start < 0 || right_start < 0 || left_start + length > static_cast<int64_t>(left.size()) ||
            right_start + length > static_cast<int64_t>(right.size())) return Value::makeBool(false);
        for (int64_t i = 0; i < length; ++i) {
            const auto a = left[static_cast<size_t>(left_start + i)];
            const auto b = right[static_cast<size_t>(right_start + i)];
            if (a == b) continue;
            if (!ignore_case || str::lowerCodeUnit(str::upperCodeUnit(a)) != str::lowerCodeUnit(str::upperCodeUnit(b))) {
                return Value::makeBool(false);
            }
        }
        return Value::makeBool(true);
    };
    registry.registerMethod(kString + "->regionMatches(ILjava/lang/String;II)Z", regionMatches);
    registry.registerMethod(kString + "->regionMatches(ZILjava/lang/String;II)Z", regionMatches);

    registry.registerMethod(kString, "substring", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        std::u16string scratch;
        const auto& units = textUnits(arg(args, 0), scratch);
        const auto length = static_cast<int32_t>(units.size());
        const int32_t begin = std::max(0, arg(args, 1).asInt());
        const int32_t requested_end = args.size() > 2 ? arg(args, 2).asInt() : length;
        const int32_t end = requested_end < 0 ? length : std::min(requested_end, length);
        if (begin >= end) return makeText({});
        return makeText(str::utf16ToUtf8(units.substr(static_cast<size_t>(begin), static_cast<size_t>(end - begin))));
    });

    registry.registerMethod(kString, "indexOf", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        const std::string source = text(arg(args, 0));
        const std::string needle = text(arg(args, 1));
        const int32_t from = args.size() > 2 ? arg(args, 2).asInt() : 0;

        const size_t byte_from = byteOffsetOfUtf16(source, from);
        const size_t position = source.find(needle, byte_from);
        if (position == std::string::npos) return Value::makeInt(-1);

        const std::string prefix = source.substr(0, position);
        return Value::makeInt(static_cast<int32_t>(str::utf16Length(prefix)));
    });

    for (const char* signature : {"(I)I", "(II)I"}) {
        registry.registerMethod(kString + "->indexOf" + signature, [](InterpreterHost&,
                                                                      const std::vector<Value>& args,
                                                                      const std::string&, const std::string&) {
            const int32_t code = arg(args, 1).asInt();
            const int32_t from = std::max(0, arg(args, 2).asInt());
            if (code < 0 || code > 0x10ffff) return Value::makeInt(-1);
            std::u16string needle;
            if (code <= 0xffff) {
                needle.push_back(static_cast<char16_t>(code));
            } else {
                const int32_t offset = code - 0x10000;
                needle.push_back(static_cast<char16_t>(0xd800 + (offset >> 10)));
                needle.push_back(static_cast<char16_t>(0xdc00 + (offset & 0x3ff)));
            }
            const size_t pos = str::utf8ToUtf16(text(arg(args, 0))).find(needle, static_cast<size_t>(from));
            return Value::makeInt(pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos));
        });
    }

    const auto initFromBytes = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaString*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        auto result = decodeBytes(host, arg(args, 1), args.size() > 2 ? &args[2] : nullptr);
        if (self && !host.callFailed()) self->value = std::move(result);
        return Value();
    };
    for (const char* parameter : {"", "Ljava/lang/String;", "Ljava/nio/charset/Charset;"}) {
        registry.registerMethod(std::string("Ljava/io/ByteArrayOutputStream;->toString(") + parameter + ")Ljava/lang/String;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* stream = static_cast<JavaObject*>(arg(args, 0).asObject());
                auto result = decodeBytes(host, stream ? stream->getField("buf") : Value(),
                                          args.size() > 1 ? &args[1] : nullptr);
                return host.callFailed() ? Value() : Value::makeString(std::move(result));
            });
    }
    registry.registerMethod(kString + "-><init>([B)V", initFromBytes);
    registry.registerMethod(kString + "-><init>([BLjava/lang/String;)V", initFromBytes);
    registry.registerMethod(kString + "-><init>([BLjava/nio/charset/Charset;)V", initFromBytes);

    const auto initFromChars = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        auto* self = dynamic_cast<JavaString*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        auto* chars = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
        if (chars == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "String char array");
            return Value();
        }
        if (self == nullptr) return Value();
        const auto offset = args.size() >= 4 ? static_cast<size_t>(args[2].asInt()) : 0;
        const auto count = args.size() >= 4 ? static_cast<size_t>(args[3].asInt()) : chars->length();
        if (offset > chars->length() || count > chars->length() - offset) {
            host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "String character slice");
            return Value();
        }
        // ASCII text encodes to the same bytes in UTF-8; other text takes the UTF-16 path.
        std::string ascii;
        ascii.reserve(count);
        size_t i = 0;
        for (; i < count; ++i) {
            const auto unit = static_cast<char16_t>(chars->elements[offset + i].asInt());
            if (unit >= 0x80) break;
            ascii.push_back(static_cast<char>(unit));
        }
        if (i == count) {
            self->value = std::move(ascii);
            return Value();
        }
        std::u16string units;
        units.reserve(count);
        for (size_t j = 0; j < count; ++j) units.push_back(static_cast<char16_t>(chars->elements[offset + j].asInt()));
        self->value = str::utf16ToUtf8(units);
        return Value();
    };
    registry.registerMethod(kString + "-><init>([C)V", initFromChars);
    registry.registerMethod(kString + "-><init>([CII)V", initFromChars);

    const auto lastIndexOf = [](InterpreterHost& host, const std::vector<Value>& args,
                                const std::string&, const std::string&) {
        std::u16string source_scratch, needle_scratch;
        const auto& source = textUnits(arg(args, 0), source_scratch);
        const auto& target = arg(args, 1);
        if (target.isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "String.lastIndexOf target");
            return Value();
        }
        const int32_t from = args.size() > 2 ? arg(args, 2).asInt() : static_cast<int32_t>(source.size());
        if (from < 0) return Value::makeInt(-1);

        std::u16string_view needle;
        if (target.type == ValueType::INT) {
            const int32_t code = target.asInt();
            if (code < 0 || code > 0x10ffff) return Value::makeInt(-1);
            if (code <= 0xffff) {
                needle_scratch.push_back(static_cast<char16_t>(code));
            } else {
                const int32_t offset = code - 0x10000;
                needle_scratch.push_back(static_cast<char16_t>(0xd800 + (offset >> 10)));
                needle_scratch.push_back(static_cast<char16_t>(0xdc00 + (offset & 0x3ff)));
            }
            needle = needle_scratch;
        } else {
            needle = textUnits(target, needle_scratch);
        }
        const auto position = source.rfind(needle, static_cast<size_t>(from));
        return Value::makeInt(position == std::u16string::npos ? -1 : static_cast<int32_t>(position));
    };
    for (const char* signature : {"(I)I", "(II)I", "(Ljava/lang/String;)I", "(Ljava/lang/String;I)I"}) {
        registry.registerMethod(kString + "->lastIndexOf" + signature, lastIndexOf);
    }

    registry.registerMethod(kString, "contains", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        return Value::makeBool(str::contains(text(arg(args, 0)), text(arg(args, 1))));
    });

    registry.registerMethod(kString, "startsWith", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        const std::string source = text(arg(args, 0));
        if (args.size() > 2) {
            const int32_t from = arg(args, 2).asInt();
            const std::string piece =
                str::utf8Substr(source, static_cast<size_t>(from > 0 ? from : 0), source.size());
            return Value::makeBool(str::startsWith(piece, text(arg(args, 1))));
        }
        return Value::makeBool(str::startsWith(source, text(arg(args, 1))));
    });

    registry.registerMethod(kString, "endsWith", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        return Value::makeBool(str::endsWith(text(arg(args, 0)), text(arg(args, 1))));
    });

    registry.registerMethod(kString, "equals", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        return Value::makeBool(text(arg(args, 0)) == text(arg(args, 1)));
    });

    registry.registerMethod(kString, "equalsIgnoreCase", [](InterpreterHost&,
                                                             const std::vector<Value>& args,
                                                             const std::string&,
                                                             const std::string&) {
        return Value::makeBool(str::toLower(text(arg(args, 0))) ==
                               str::toLower(text(arg(args, 1))));
    });

    registry.registerMethod(kString, "hashCode", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        uint32_t hash = 0;
        for (const char16_t unit : str::utf8ToUtf16(text(arg(args, 0)))) hash = 31 * hash + unit;
        return Value::makeInt(static_cast<int32_t>(hash));
    });

    registry.registerMethod(kString, "trim", [](InterpreterHost&, const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
        return makeText(str::trim(text(arg(args, 0))));
    });

    registry.registerMethod(kString, "toLowerCase", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        return makeText(str::toLower(text(arg(args, 0))));
    });

    registry.registerMethod(kString, "toUpperCase", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        return makeText(str::toUpper(text(arg(args, 0))));
    });

    registry.registerMethod(kString, "replace", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        return makeText(str::replaceAll(text(arg(args, 0)), text(arg(args, 1)),
                                        text(arg(args, 2))));
    });
    registry.registerMethod(kString + "->replace(CC)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto source = str::utf8ToUtf16(text(arg(args, 0)));
            std::replace(source.begin(), source.end(), static_cast<char16_t>(arg(args, 1).asInt()),
                         static_cast<char16_t>(arg(args, 2).asInt()));
            return makeText(str::utf16ToUtf8(source));
        });

    for (const std::string method : {"replaceAll", "replaceFirst", "matches"}) {
        registry.registerMethod(kString, method,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                const auto is_null = [](const Value& value) {
                    return value.isNull() || value.type == ValueType::VOID ||
                        (value.type == ValueType::INT && value.asInt() == 0);
                };
                const auto& pattern_arg = arg(args, 1);
                const auto& replacement = arg(args, 2);
                const bool matches = name == "matches";
                if (is_null(pattern_arg) || (!matches && is_null(replacement))) {
                    host.throwException("Ljava/lang/NullPointerException;", "Null regular expression argument");
                    return Value();
                }
                JavaPattern pattern(text(pattern_arg));
                if (!pattern.valid) {
                    host.throwException("Ljava/util/regex/PatternSyntaxException;", "Invalid String regular expression");
                    return Value();
                }
                auto input = text(arg(args, 0));
                if (matches) return Value::makeBool(JavaMatcher(&pattern, input).doMatches());
                return pattern.replace(host, input, text(replacement), name == "replaceFirst");
            });
    }

    registry.registerMethod(kString, "concat", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        return makeText(text(arg(args, 0)) + text(arg(args, 1)));
    });

    // split 需要构造数组，因此使用带 host 的版本
    registry.registerMethod(kString, "split", [](InterpreterHost& host,
                                                 const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
        const std::string source = text(arg(args, 0));
        const std::string pattern = text(arg(args, 1));

        std::vector<std::string> parts;
        const int32_t limit = arg(args, 2).asInt();
        try {
            const std::regex expression(pattern);
            size_t start = 0;
            for (std::sregex_iterator match(source.begin(), source.end(), expression), end;
                 match != end; ++match) {
                if (limit > 0 && parts.size() >= static_cast<size_t>(limit - 1)) break;
                const size_t position = static_cast<size_t>(match->position());
                if (position == 0 && match->length() == 0) continue;
                parts.push_back(source.substr(start, position - start));
                start = position + match->length();
            }
            parts.push_back(source.substr(start));
            if (limit == 0 && parts.size() > 1) {
                while (!parts.empty() && parts.back().empty()) parts.pop_back();
            }
        } catch (const std::regex_error&) {
            host.throwException("Ljava/util/regex/PatternSyntaxException;", "Invalid split pattern");
            return Value();
        }

        auto* array = host.newArray(ValueType::OBJECT, parts.size());
        if (array == nullptr) return Value::makeObject(nullptr);
        array->class_name = "[Ljava/lang/String;";
        for (size_t i = 0; i < parts.size(); ++i) {
            array->elements[i] = Value::makeString(parts[i]);
        }
        return Value::makeArray(array);
    });

    registry.registerMethod(kString, "toCharArray", [](InterpreterHost& host,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
        const auto chars = str::utf8ToUtf16(text(arg(args, 0)));
        auto* array = host.newArray(ValueType::CHAR, chars.size());
        if (array == nullptr) return Value::makeObject(nullptr);
        for (size_t i = 0; i < chars.size(); ++i) {
            Value value(ValueType::CHAR);
            value.data.c = chars[i];
            array->elements[i] = value;
        }
        return Value::makeArray(array);
    });

    registry.registerMethod(kString, "getBytes", [](InterpreterHost& host,
                                                    const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        std::string source = text(arg(args, 0));
        if (args.size() > 1) {
            if (args[1].isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "String.getBytes charset");
                return Value();
            }
            auto encoded = encodeJavaText(source, charsetName(args[1]));
            if (!encoded) {
                host.throwException("Ljava/io/UnsupportedEncodingException;", "String.getBytes charset");
                return Value();
            }
            source = std::move(*encoded);
        }
        auto* array = host.newArray(ValueType::BYTE, source.size());
        if (array == nullptr) return Value::makeObject(nullptr);
        for (size_t i = 0; i < source.size(); ++i) {
            array->bytes[i] = static_cast<int8_t>(source[i]);
        }
        return Value::makeArray(array);
    });

    registry.registerMethod(kString, "valueOf", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        const Value& value = arg(args, 0);
        if (value.type == ValueType::STRING) return value;
        if (value.isReference() && value.asObject() == nullptr) return makeText("null");
        return makeText(value.toString());
    });
    registry.registerMethod(kString + "->valueOf(Ljava/lang/Object;)Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            return stringValueOfObject(host, arg(args, 0));
        });
    registry.registerMethod(kString + "->valueOf(C)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto character = static_cast<char16_t>(arg(args, 0).asInt());
            return makeText(str::utf16ToUtf8(std::u16string(1, character)));
        });

    const auto compare = [](InterpreterHost& host, const std::vector<Value>& args,
                            const std::string&, const std::string& name) {
        if (args[1].isNull() || (args[1].type == ValueType::INT && !args[1].asInt())) {
            host.throwException("Ljava/lang/NullPointerException;", "String comparison argument");
            return Value();
        }
        std::u16string left, right;
        const auto& a = textUnits(args[0], left);
        const auto& b = textUnits(args[1], right);
        for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            if (a[i] == b[i]) continue;
            if (name == "compareTo") return Value::makeInt(a[i] - b[i]);
            const int delta = str::lowerCodeUnit(str::upperCodeUnit(a[i])) - str::lowerCodeUnit(str::upperCodeUnit(b[i]));
            if (delta) return Value::makeInt(delta);
        }
        return Value::makeInt(static_cast<int32_t>(a.size()) - static_cast<int32_t>(b.size()));
    };
    registry.registerMethod(kString, "compareTo", compare);
    registry.registerMethod(kString + "->compareToIgnoreCase(Ljava/lang/String;)I", compare);

    registry.registerMethod(kString, "<init>", [](InterpreterHost&, const std::vector<Value>&,
                                                  const std::string&, const std::string&) {
        return Value();
    });

    // ---------------- StringBuilder / StringBuffer ----------------

    for (const std::string& builder : {kBuilder, kBuffer}) {
        registry.registerMethod(builder + "->appendCodePoint(I)" + builder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                const auto point = static_cast<uint32_t>(arg(args, 1).asInt());
                if (point > 0x10ffff) {
                    host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid Unicode code point");
                    return Value();
                }
                std::u16string units;
                if (point < 0x10000) {
                    units.push_back(static_cast<char16_t>(point));
                } else {
                    units.push_back(static_cast<char16_t>(0xd800 + ((point - 0x10000) >> 10)));
                    units.push_back(static_cast<char16_t>(0xdc00 + ((point - 0x10000) & 0x3ff)));
                }
                self->buffer += str::utf16ToUtf8(units);
                return arg(args, 0);
            });
        const NativeHandler append_character =
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                self->buffer += str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(arg(args, 1).asInt())));
                return arg(args, 0);
            };
        registry.registerMethod(builder + "->append(C)" + builder, append_character);
        registry.registerMethod(builder + "->append(C)Ljava/lang/Appendable;", append_character);
        registry.registerMethod(builder + "->append(I)" + builder,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                self->buffer += std::to_string(arg(args, 1).asInt());
                return arg(args, 0);
            });
        registry.registerMethod(builder + "->append(Ljava/lang/Object;)" + builder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                const auto value = stringValueOfObject(host, arg(args, 1));
                if (host.callFailed()) return Value();
                self->buffer += value.isNull() ? "null" : javaStringOf(value);
                return arg(args, 0);
            });
        const NativeHandler append_sequence =
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (!self) return args[0];
                const auto& value = arg(args, 1);
                self->buffer += value.isNull() || value.type == ValueType::VOID ||
                    (value.type == ValueType::INT && value.asInt() == 0) ? "null" : javaStringOf(value);
                return args[0];
            };
        registry.registerMethod(builder + "->append(Ljava/lang/CharSequence;)" + builder, append_sequence);
        registry.registerMethod(builder + "->append(Ljava/lang/CharSequence;)Ljava/lang/Appendable;", append_sequence);
        registry.registerMethod(builder + "->append(Z)" + builder,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                self->buffer += arg(args, 1).asBool() ? "true" : "false";
                return arg(args, 0);
            });
        registry.registerMethod(builder + "->append([CII)" + builder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                auto* chars = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
                if (chars == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "StringBuilder character array");
                    return Value();
                }
                if (self == nullptr) return Value();
                const auto start = static_cast<size_t>(arg(args, 2).asInt());
                const auto length = static_cast<size_t>(arg(args, 3).asInt());
                if (start > chars->length() || length > chars->length() - start) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "StringBuilder character slice");
                    return Value();
                }
                std::u16string slice;
                slice.reserve(length);
                for (size_t i = 0; i < length; ++i) slice.push_back(static_cast<char16_t>(chars->get(start + i).asInt()));
                self->buffer += str::utf16ToUtf8(slice);
                return arg(args, 0);
            });
        const NativeHandler append_sequence_slice =
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (self == nullptr) return Value();
                const auto& value = arg(args, 1);
                const auto source = str::utf8ToUtf16(value.isNull() || value.type == ValueType::INT ? "null" : text(value));
                const auto start = static_cast<size_t>(arg(args, 2).asInt());
                const auto end = static_cast<size_t>(arg(args, 3).asInt());
                if (start > end || end > source.size()) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "StringBuilder sequence slice");
                    return Value();
                }
                self->buffer += str::utf16ToUtf8(source.substr(start, end - start));
                return arg(args, 0);
            };
        registry.registerMethod(builder + "->append(Ljava/lang/CharSequence;II)" + builder, append_sequence_slice);
        registry.registerMethod(builder + "->append(Ljava/lang/CharSequence;II)Ljava/lang/Appendable;", append_sequence_slice);
        registry.registerMethod(builder, "delete",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* object = static_cast<JavaObject*>(arg(args, 0).asObject());
                auto* self = dynamic_cast<JavaStringBuilder*>(object);
                if (self == nullptr) return Value();
                const auto start = arg(args, 1).asInt();
                const auto end = arg(args, 2).asInt();
                auto text = str::utf8ToUtf16(self->buffer);
                if (start < 0 || static_cast<size_t>(start) > text.size() || start > end) {
                    host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "StringBuilder.delete range");
                    return Value();
                }
                text.erase(static_cast<size_t>(start), static_cast<size_t>(end - start));
                self->buffer = str::utf16ToUtf8(text);
                return arg(args, 0);
            });
        registry.registerMethod(builder + "->deleteCharAt(I)" + builder,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (!self) return Value();
                const auto index = static_cast<size_t>(arg(args, 1).asInt());
                auto units = str::utf8ToUtf16(self->buffer);
                if (index >= units.size()) {
                    host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "StringBuilder.deleteCharAt index");
                    return Value();
                }
                units.erase(index, 1);
                self->buffer = str::utf16ToUtf8(units);
                return arg(args, 0);
            });
        const auto initFromText = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string&) {
            const auto& input = arg(args, 1);
            if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "StringBuilder initial text");
                return Value();
            }
            auto* self = dynamic_cast<JavaStringBuilder*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (self) self->buffer = javaStringOf(input);
            return Value();
        };
        registry.registerMethod(builder + "-><init>(Ljava/lang/String;)V", initFromText);
        registry.registerMethod(builder + "-><init>(Ljava/lang/CharSequence;)V", initFromText);
        registry.registerMethod(builder, "<init>", [](InterpreterHost&, const std::vector<Value>&,
                                                     const std::string&, const std::string&) {
            // 对象由 new-instance 创建，构造方法只需保证不报错
            return Value();
        });

        registry.registerMethod(builder, "append", [](InterpreterHost&, const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
            if (args.empty()) return Value();

            auto* object = static_cast<JavaObject*>(args[0].asObject());
            auto* sb = dynamic_cast<JavaStringBuilder*>(object);
            if (sb == nullptr) return args[0];

            const Value& piece = arg(args, 1);
            if (piece.type == ValueType::STRING) {
                sb->buffer += piece.stringValue();
            } else if (piece.type == ValueType::CHAR) {
                sb->buffer.push_back(static_cast<char>(piece.data.c));
            } else if (piece.type == ValueType::BOOLEAN) {
                sb->buffer += piece.data.z ? "true" : "false";
            } else if (piece.type == ValueType::DOUBLE) {
                sb->buffer += str::formatDouble(piece.data.d);
            } else if (piece.type == ValueType::FLOAT) {
                sb->buffer += str::formatFloat(piece.data.f);
            } else if (piece.type == ValueType::LONG) {
                sb->buffer += std::to_string(piece.data.j);
            } else if (piece.type == ValueType::INT) {
                sb->buffer += std::to_string(piece.data.i);
            } else if (piece.type == ValueType::VOID ||
                       (piece.isReference() && piece.asObject() == nullptr)) {
                sb->buffer += "null";
            } else {
                sb->buffer += javaStringOf(piece);
            }
            return args[0];
        });

        registry.registerMethod(builder, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
            auto* object = args.empty() ? nullptr : static_cast<JavaObject*>(args[0].asObject());
            auto* sb = dynamic_cast<JavaStringBuilder*>(object);
            return Value::makeString(sb != nullptr ? sb->buffer : std::string());
        });

        registry.registerMethod(builder, "length", [](InterpreterHost&, const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
            auto* object = args.empty() ? nullptr : static_cast<JavaObject*>(args[0].asObject());
            auto* sb = dynamic_cast<JavaStringBuilder*>(object);
            return Value::makeInt(sb != nullptr
                                      ? static_cast<int32_t>(str::utf16Length(sb->buffer))
                                      : 0);
        });

        const auto substring = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
            const auto source = str::utf8ToUtf16(text(arg(args, 0)));
            const auto begin = arg(args, 1).asInt();
            const auto end = args.size() == 3 ? arg(args, 2).asInt() : static_cast<int32_t>(source.size());
            if (begin < 0 || end < begin || static_cast<size_t>(end) > source.size()) {
                host.throwException("Ljava/lang/StringIndexOutOfBoundsException;", "StringBuilder substring range");
                return Value();
            }
            return makeText(str::utf16ToUtf8(source.substr(begin, end - begin)));
        };
        registry.registerMethod(builder + "->substring(I)Ljava/lang/String;", substring);
        registry.registerMethod(builder + "->substring(II)Ljava/lang/String;", substring);

        const auto lastIndexOf = [](InterpreterHost& host, const std::vector<Value>& args,
                                    const std::string&, const std::string&) {
            const auto& needle = arg(args, 1);
            if (needle.isNull() || (needle.type == ValueType::INT && needle.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "StringBuilder search text");
                return Value();
            }
            const auto source = str::utf8ToUtf16(text(arg(args, 0)));
            const auto start = args.size() == 3 ? arg(args, 2).asInt() : static_cast<int32_t>(source.size());
            if (start < 0) return Value::makeInt(-1);
            const auto index = source.rfind(str::utf8ToUtf16(text(needle)), static_cast<size_t>(start));
            return Value::makeInt(index == std::u16string::npos ? -1 : static_cast<int32_t>(index));
        };
        registry.registerMethod(builder + "->lastIndexOf(Ljava/lang/String;)I", lastIndexOf);
        registry.registerMethod(builder + "->lastIndexOf(Ljava/lang/String;I)I", lastIndexOf);

        registry.registerMethod(builder, "reverse", [](InterpreterHost&, const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
            auto* object = args.empty() ? nullptr : static_cast<JavaObject*>(args[0].asObject());
            if (auto* sb = dynamic_cast<JavaStringBuilder*>(object)) {
                std::reverse(sb->buffer.begin(), sb->buffer.end());
            }
            return args.empty() ? Value() : args[0];
        });

        registry.registerMethod(builder, "setLength", [](InterpreterHost&, const std::vector<Value>& args,
                                                         const std::string&, const std::string&) {
            auto* object = args.empty() ? nullptr : static_cast<JavaObject*>(args[0].asObject());
            if (auto* sb = dynamic_cast<JavaStringBuilder*>(object)) {
                const int32_t length = arg(args, 1).asInt();
                if (length <= 0) {
                    sb->buffer.clear();
                } else if (static_cast<size_t>(length) < sb->buffer.size()) {
                    sb->buffer.resize(static_cast<size_t>(length));
                }
            }
            return Value();
        });

        registry.registerMethod(builder, "insert", [](InterpreterHost&, const std::vector<Value>& args,
                                                      const std::string&, const std::string&) {
            auto* object = args.empty() ? nullptr : static_cast<JavaObject*>(args[0].asObject());
            if (auto* sb = dynamic_cast<JavaStringBuilder*>(object)) {
                const int32_t position = arg(args, 1).asInt();
                const std::string piece = text(arg(args, 2));
                if (position < 0) sb->buffer = piece + sb->buffer;
                else if (static_cast<size_t>(position) >= sb->buffer.size()) sb->buffer += piece;
                else sb->buffer.insert(static_cast<size_t>(position), piece);
            }
            return args.empty() ? Value() : args[0];
        });
    }
}

} // namespace tvbox
