#include "runtime/builtin_methods.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <stdexcept>

#include <tommath.h>

namespace tvbox {
namespace {

constexpr char kBigInteger[] = "Ljava/math/BigInteger;";
constexpr int kMaxBits = 8 * 1024 * 1024;
constexpr char kNumber[] = "@bigInteger";

struct MathError {
    mp_err code;
};

void check(mp_err result) {
    if (result != MP_OKAY) throw MathError{result};
}

void checkBitLimit(int64_t bits) {
    if (bits > kMaxBits) throw std::overflow_error("BigInteger exceeds runtime size limit");
}

struct Integer {
    mp_int value;
    Integer() { check(mp_init(&value)); }
    ~Integer() { mp_clear(&value); }
    Integer(const Integer&) = delete;
    Integer& operator=(const Integer&) = delete;
};

JavaObject* object(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

void read(const Value& input, Integer& number) {
    const auto* instance = object(input);
    if (instance == nullptr) throw std::invalid_argument("null BigInteger");
    const auto bytes = instance->getField(kNumber).stringValue();
    if (bytes.empty()) throw MathError{MP_VAL};
    check(mp_from_sbin(&number.value, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()));
}

void write(JavaObject& target, const Integer& number) {
    std::string bytes(mp_sbin_size(&number.value), '\0');
    size_t written = 0;
    check(mp_to_sbin(&number.value, reinterpret_cast<unsigned char*>(bytes.data()), bytes.size(), &written));
    bytes.resize(written);
    target.setField(kNumber, Value::makeString(bytes));
}

Value box(InterpreterHost& host, const Integer& number) {
    auto* target = host.newObject(kBigInteger);
    write(*target, number);
    return Value::makeObject(target);
}

Value toBytes(InterpreterHost& host, const Integer& number) {
    const bool negative = mp_isneg(&number.value) == MP_YES;
    Integer encoded;
    if (negative) {
        check(mp_complement(&number.value, &encoded.value));
    } else {
        check(mp_copy(&number.value, &encoded.value));
    }
    const auto length = static_cast<size_t>(mp_count_bits(&encoded.value) / 8 + 1);
    std::vector<unsigned char> bytes(length, 0);
    const auto magnitude = mp_ubin_size(&encoded.value);
    if (magnitude > 0) {
        check(mp_to_ubin(&encoded.value, bytes.data() + length - magnitude, magnitude, nullptr));
    }
    auto* result = host.newArray(ValueType::BYTE, length);
    for (size_t index = 0; index < length; ++index) {
        const auto byte = negative ? bytes[index] ^ 0xff : bytes[index];
        result->set(index, Value::makeInt(static_cast<int8_t>(byte)));
    }
    return Value::makeArray(result);
}

Value invoke(InterpreterHost& host, const std::vector<Value>& args,
             const std::string&, const std::string& method) {
    try {
        Integer left;
        if (method == "valueOf") {
            mp_set_i64(&left.value, args[0].asLong());
            return box(host, left);
        }
        if (method == "<init>") {
            const bool has_sign = args.size() == 3;
            const auto* input = dynamic_cast<JavaArray*>(object(args[has_sign ? 2 : 1]));
            if (!input) throw std::invalid_argument("null BigInteger byte array");
            if (!has_sign && input->length() == 0) {
                host.throwException("Ljava/lang/NumberFormatException;", "Zero length BigInteger");
                return {};
            }
            if (input->length() > kMaxBits / 8) checkBitLimit(kMaxBits + 1);
            std::vector<unsigned char> bytes(input->length());
            for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<unsigned char>(input->get(i).asInt());
            if (!bytes.empty()) check(mp_from_ubin(&left.value, bytes.data(), bytes.size()));
            if (has_sign) {
                const int sign = args[1].asInt();
                if (sign < -1 || sign > 1 || (sign == 0 && !mp_iszero(&left.value))) {
                    host.throwException("Ljava/lang/NumberFormatException;", "Invalid BigInteger signum");
                    return {};
                }
                if (sign < 0) check(mp_neg(&left.value, &left.value));
            } else if ((bytes.front() & 0x80) != 0) {
                Integer modulus;
                check(mp_2expt(&modulus.value, static_cast<int>(bytes.size() * 8)));
                check(mp_sub(&left.value, &modulus.value, &left.value));
            }
            write(*object(args[0]), left);
            return {};
        }
        read(args[0], left);
        if (method == "toByteArray") return toBytes(host, left);
        if (method == "toString") {
            const int requested_radix = args.size() > 1 ? args[1].asInt() : 10;
            const int radix = requested_radix >= 2 && requested_radix <= 36 ? requested_radix : 10;
            int size = 0;
            check(mp_radix_size(&left.value, radix, &size));
            std::string result(static_cast<size_t>(size), '\0');
            size_t written = 0;
            check(mp_to_radix(&left.value, result.data(), result.size(), &written, radix));
            result.resize(written - 1);
            std::transform(result.begin(), result.end(), result.begin(), [](char digit) {
                return digit >= 'A' && digit <= 'Z' ? static_cast<char>(digit - 'A' + 'a') : digit;
            });
            return Value::makeString(result);
        }
        Integer result;
        if (method == "shiftLeft" || method == "shiftRight") {
            auto shift = static_cast<int64_t>(args[1].asInt());
            if (method == "shiftRight") shift = -shift;
            if (shift > 0 && mp_iszero(&left.value) != MP_YES) {
                checkBitLimit(shift + mp_count_bits(&left.value));
                check(mp_mul_2d(&left.value, static_cast<int>(shift), &result.value));
            } else if (shift <= 0) {
                if (-shift > mp_count_bits(&left.value)) {
                    mp_set_i64(&result.value, mp_isneg(&left.value) == MP_YES ? -1 : 0);
                } else {
                    check(mp_signed_rsh(&left.value, static_cast<int>(-shift), &result.value));
                }
            }
        } else {
            Integer right;
            read(args[1], right);
            if (method == "compareTo") return Value::makeInt(static_cast<int32_t>(mp_cmp(&left.value, &right.value)));
            if (method == "add") check(mp_add(&left.value, &right.value, &result.value));
            else if (method == "subtract") check(mp_sub(&left.value, &right.value, &result.value));
            else if (method == "multiply") {
                checkBitLimit(mp_count_bits(&left.value) + mp_count_bits(&right.value));
                check(mp_mul(&left.value, &right.value, &result.value));
            } else if (method == "and") check(mp_and(&left.value, &right.value, &result.value));
            else if (method == "mod") {
                if (mp_cmp_d(&right.value, 0) != MP_GT) {
                    host.throwException("Ljava/lang/ArithmeticException;", "BigInteger: modulus not positive");
                    return {};
                }
                check(mp_mod(&left.value, &right.value, &result.value));
            }
        }
        checkBitLimit(mp_count_bits(&result.value));
        return box(host, result);
    } catch (const std::invalid_argument& error) {
        host.throwException("Ljava/lang/NullPointerException;", error.what());
    } catch (const std::overflow_error& error) {
        host.throwException("Ljava/lang/ArithmeticException;", error.what());
    } catch (const MathError& error) {
        host.throwException(error.code == MP_MEM ? "Ljava/lang/OutOfMemoryError;" : "Ljava/lang/ArithmeticException;",
                            mp_error_to_string(error.code));
    }
    return {};
}

Value randomInteger(InterpreterHost& host, const std::vector<Value>& args,
                    const std::string&, const std::string&) {
    const int bits = args[1].asInt();
    auto* random = object(args[2]);
    if (bits < 0 || bits > kMaxBits || !random) {
        host.throwException(!random ? "Ljava/lang/NullPointerException;" : "Ljava/lang/IllegalArgumentException;",
                            "BigInteger random constructor arguments");
        return {};
    }
    auto* bytes = host.newArray(ValueType::BYTE, (static_cast<size_t>(bits) + 7) / 8);
    if (!bytes) return {};
    const auto input = Value::makeArray(bytes);
    host.callMethod(random->class_name, "nextBytes", "([B)V", {args[2], input});
    if (host.callFailed()) return {};
    if (bits % 8) bytes->bytes.front() &= static_cast<int8_t>((1u << (bits % 8)) - 1);
    return invoke(host, {args[0], Value::makeInt(1), input}, {}, "<init>");
}

Value parseInteger(InterpreterHost& host, const std::vector<Value>& args,
                   const std::string&, const std::string&) {
    if (args[1].isNull()) {
        host.throwException("Ljava/lang/NullPointerException;", "BigInteger string");
        return {};
    }
    const auto text = args[1].asString();
    const int radix = args.size() == 3 ? args[2].asInt() : 10;
    const size_t start = !text.empty() && (text[0] == '+' || text[0] == '-') ? 1 : 0;
    if (radix < 2 || radix > 36 || text.size() <= start || text.size() > kMaxBits) {
        host.throwException("Ljava/lang/NumberFormatException;", "Invalid BigInteger input");
        return {};
    }
    std::string digits;
    digits.reserve(text.size());
    if (text[0] == '-') digits.push_back('-');
    for (size_t i = start; i < text.size(); ++i) {
        const char c = text[i];
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10
                        : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : -1;
        if (digit < 0 || digit >= radix) {
            host.throwException("Ljava/lang/NumberFormatException;", "Invalid BigInteger digit");
            return {};
        }
        digits.push_back(digit < 10 ? static_cast<char>('0' + digit) : static_cast<char>('A' + digit - 10));
    }
    try {
        Integer result;
        check(mp_read_radix(&result.value, digits.c_str(), radix));
        checkBitLimit(mp_count_bits(&result.value));
        write(*object(args[0]), result);
    } catch (const MathError& error) {
        host.throwException(error.code == MP_MEM ? "Ljava/lang/OutOfMemoryError;" : "Ljava/lang/NumberFormatException;",
                            mp_error_to_string(error.code));
    } catch (const std::overflow_error& error) {
        host.throwException("Ljava/lang/ArithmeticException;", error.what());
    }
    return {};
}

constexpr char kDecimal[] = "Ljava/math/BigDecimal;";
constexpr int kMaxDecimalScale = 4096;
struct Decimal {
    Integer coefficient;
    int scale = 0;
};

int decimalScale(int64_t scale) {
    if (scale < -kMaxDecimalScale || scale > kMaxDecimalScale) throw MathError{MP_VAL};
    return static_cast<int>(scale);
}

void scaleByPowerOfTen(Integer& number, int power) {
    if (power == 0 || mp_iszero(&number.value)) return;
    Integer base, factor;
    mp_set_i64(&base.value, 10);
    check(mp_expt_n(&base.value, power, &factor.value));
    check(mp_mul(&number.value, &factor.value, &number.value));
}

void readDecimal(const Value& value, Decimal& result) {
    read(value, result.coefficient);
    result.scale = object(value)->getField("@decimalScale").asInt();
}

Value boxDecimal(InterpreterHost& host, const Decimal& value) {
    auto* result = host.newObject(kDecimal);
    if (!result) return {};
    write(*result, value.coefficient);
    result->setField("@decimalScale", Value::makeInt(value.scale));
    return Value::makeObject(result);
}

void parseDouble(double input, Decimal& result) {
    if (!std::isfinite(input)) throw std::invalid_argument("Non-finite BigDecimal value");
    char buffer[64];
    const auto chars = std::to_chars(buffer, buffer + sizeof(buffer), input, std::chars_format::general);
    if (chars.ec != std::errc{}) throw MathError{MP_VAL};
    std::string digits(buffer, chars.ptr);
    int exponent = 0;
    if (const auto separator = digits.find_first_of("eE"); separator != std::string::npos) {
        exponent = std::stoi(digits.substr(separator + 1));
        digits.resize(separator);
    }
    if (const auto dot = digits.find('.'); dot != std::string::npos) {
        result.scale = static_cast<int>(digits.size() - dot - 1);
        digits.erase(dot, 1);
    } else {
        digits.push_back('0');
        result.scale = 1;
    }
    result.scale = decimalScale(result.scale - exponent);
    check(mp_read_radix(&result.coefficient.value, digits.c_str(), 10));
}

void parseDecimal(InterpreterHost& host, const std::string& input, Decimal& result) {
    const auto units = str::utf8ToUtf16(input);
    const auto invalid = [] { throw std::invalid_argument("Invalid BigDecimal literal"); };
    const auto digit = [&host](char16_t c) {
        if (c < 128) return c >= u'0' && c <= u'9' ? static_cast<int>(c - u'0') : -1;
        return host.callMethod("Ljava/lang/Character;", "digit", "(CI)I",
                               {Value::makeInt(c), Value::makeInt(10)}).asInt();
    };
    size_t pos = 0;
    std::string digits;
    if (pos < units.size() && (units[pos] == u'+' || units[pos] == u'-')) {
        if (units[pos] == u'-') digits += '-';
        ++pos;
    }
    const auto sign_length = digits.size();
    bool fractional = false;
    int64_t fraction_digits = 0;
    for (; pos < units.size() && units[pos] != u'e' && units[pos] != u'E'; ++pos) {
        if (units[pos] == u'.' && !fractional) {
            fractional = true;
            continue;
        }
        const auto value = digit(units[pos]);
        if (value < 0) invalid();
        digits += static_cast<char>('0' + value);
        if (fractional) ++fraction_digits;
    }
    if (digits.size() == sign_length) invalid();
    int64_t exponent = 0;
    if (pos < units.size()) {
        ++pos;
        const bool negative = pos < units.size() && units[pos] == u'-';
        if (pos < units.size() && (units[pos] == u'+' || units[pos] == u'-')) ++pos;
        if (pos == units.size()) invalid();
        for (; pos < units.size(); ++pos) {
            const auto value = digit(units[pos]);
            if (value < 0) invalid();
            exponent = exponent * 10 + value;
            if (exponent > INT32_MAX) invalid();
        }
        if (negative) exponent = -exponent;
    }
    const auto scale = fraction_digits - exponent;
    // Bound both the coefficient and the scale before allocating arbitrary-precision data.
    if (scale < -kMaxDecimalScale || scale > kMaxDecimalScale ||
        digits.size() - sign_length > static_cast<size_t>(kMaxBits / 4)) invalid();
    result.scale = static_cast<int>(scale);
    check(mp_read_radix(&result.coefficient.value, digits.c_str(), 10));
}

void divideRounded(Integer& numerator, Integer& divisor, Integer& quotient, int mode) {
    Integer remainder;
    check(mp_div(&numerator.value, &divisor.value, &quotient.value, &remainder.value));
    if (mp_iszero(&remainder.value)) return;
    const bool negative = mp_isneg(&numerator.value) != mp_isneg(&divisor.value);
    bool increment = false;
    switch (mode) {
        case 0: increment = true; break;             // UP
        case 1: break;                              // DOWN
        case 2: increment = !negative; break;        // CEILING
        case 3: increment = negative; break;         // FLOOR
        case 4: case 5: case 6: {                    // HALF_UP, HALF_DOWN, HALF_EVEN
            check(mp_mul_2(&remainder.value, &remainder.value));
            const auto comparison = mp_cmp_mag(&remainder.value, &divisor.value);
            increment = comparison == MP_GT || (comparison == MP_EQ &&
                (mode == 4 || (mode == 6 && mp_isodd(&quotient.value))));
            break;
        }
        default: throw MathError{MP_VAL};            // UNNECESSARY
    }
    if (increment) {
        if (negative) check(mp_sub_d(&quotient.value, 1, &quotient.value));
        else check(mp_add_d(&quotient.value, 1, &quotient.value));
    }
}

std::string decimalDigits(const Decimal& left) {
    int length = 0;
    check(mp_radix_size(&left.coefficient.value, 10, &length));
    std::string digits(static_cast<size_t>(length), '\0');
    size_t written = 0;
    check(mp_to_radix(&left.coefficient.value, digits.data(), digits.size(), &written, 10));
    digits.resize(written - 1);
    return digits;
}

std::string formatDecimal(const Decimal& value, bool plain) {
    auto digits = decimalDigits(value);
    const size_t sign = digits.front() == '-' ? 1 : 0;
    const auto precision = static_cast<int>(digits.size() - sign);
    const auto exponent = precision - value.scale - 1;
    if (!plain && (value.scale < 0 || exponent < -6)) {
        if (precision > 1) digits.insert(sign + 1, ".");
        digits += exponent > 0 ? "E+" : "E";
        digits += std::to_string(exponent);
    } else if (value.scale <= 0) {
        if (digits != "0") digits.append(-value.scale, '0');
    } else if (value.scale < precision) {
        digits.insert(digits.size() - value.scale, ".");
    } else {
        digits.insert(sign, value.scale - precision, '0');
        digits.insert(sign, "0.");
    }
    return digits;
}

Value decimalCall(InterpreterHost& host, const std::vector<Value>& args,
                  const std::string&, const std::string& method) {
    try {
        Decimal result;
        if (method == "<init>") {
            if (args[1].type == ValueType::INT || args[1].type == ValueType::LONG) {
                mp_set_i64(&result.coefficient.value, args[1].asLong());
            } else {
                if (args[1].isNull()) {
                    host.throwException("Ljava/lang/NullPointerException;", "BigDecimal input");
                    return {};
                }
                parseDecimal(host, javaStringOf(args[1]), result);
            }
            auto* target = object(args[0]);
            write(*target, result.coefficient);
            target->setField("@decimalScale", Value::makeInt(result.scale));
            return {};
        }
        if (method == "valueOf") {
            if (args[0].type == ValueType::DOUBLE) parseDouble(args[0].asDouble(), result);
            else mp_set_i64(&result.coefficient.value, args[0].asLong());
            return boxDecimal(host, result);
        }
        Decimal left;
        readDecimal(args[0], left);
        if (method == "scale") return Value::makeInt(left.scale);
        if (method == "toString" || method == "toPlainString") {
            return Value::makeString(formatDecimal(left, method == "toPlainString"));
        }
        if (method == "doubleValue") {
            auto digits = decimalDigits(left);
            digits += 'e';
            digits += std::to_string(-left.scale);
            return Value::makeDouble(std::strtod(digits.c_str(), nullptr));
        }
        if (method == "stripTrailingZeros" || method == "abs") {
            result.scale = left.scale;
            if (method == "abs") check(mp_abs(&left.coefficient.value, &result.coefficient.value));
            else if (mp_iszero(&left.coefficient.value)) result.scale = 0;
            else {
                check(mp_copy(&left.coefficient.value, &result.coefficient.value));
                Integer quotient;
                while (result.scale > -kMaxDecimalScale) {
                    mp_digit remainder = 0;
                    check(mp_div_d(&result.coefficient.value, 10, &quotient.value, &remainder));
                    if (remainder) break;
                    mp_exch(&quotient.value, &result.coefficient.value);
                    --result.scale;
                }
            }
            return boxDecimal(host, result);
        }
        Decimal right;
        if (method == "setScale" || method == "divide") {
            const bool rescale = method == "setScale";
            const auto* rounding = object(args.back());
            if (!rounding) throw std::invalid_argument("null RoundingMode");
            // divide(divisor, roundingMode) preserves this.scale(), including negative scales.
            result.scale = !rescale && args.size() == 3 ? left.scale : decimalScale(args[rescale ? 1 : 2].asInt());
            if (rescale) mp_set_i64(&right.coefficient.value, 1);
            else readDecimal(args[1], right);
            const int power = result.scale + right.scale - left.scale;
            scaleByPowerOfTen(left.coefficient, std::max(0, power));
            scaleByPowerOfTen(right.coefficient, std::max(0, -power));
            divideRounded(left.coefficient, right.coefficient, result.coefficient,
                          rounding->getField("ordinal").asInt());
        } else {
            readDecimal(args[1], right);
            result.scale = std::max(left.scale, right.scale);
            scaleByPowerOfTen(left.coefficient, result.scale - left.scale);
            scaleByPowerOfTen(right.coefficient, result.scale - right.scale);
            if (method == "compareTo") return Value::makeInt(mp_cmp(&left.coefficient.value, &right.coefficient.value));
            if (method == "add") check(mp_add(&left.coefficient.value, &right.coefficient.value, &result.coefficient.value));
            else check(mp_div(&left.coefficient.value, &right.coefficient.value, nullptr, &result.coefficient.value));
        }
        return boxDecimal(host, result);
    } catch (const std::invalid_argument& error) {
        host.throwException(method == "valueOf" || method == "<init>"
            ? "Ljava/lang/NumberFormatException;" : "Ljava/lang/NullPointerException;", error.what());
    } catch (const MathError& error) {
        host.throwException(error.code == MP_MEM ? "Ljava/lang/OutOfMemoryError;" : "Ljava/lang/ArithmeticException;",
                            mp_error_to_string(error.code));
    }
    return {};
}

} // namespace

void registerBigIntegerBuiltins(BuiltinRegistry& registry) {
    const std::string decimal = kDecimal;
    for (const auto* signature : {"<init>(I)V", "<init>(J)V", "<init>(Ljava/lang/String;)V"}) {
        registry.registerMethod(decimal + "->" + signature, decimalCall);
    }
    for (const auto* signature : {"valueOf(J)", "valueOf(D)", "abs()", "stripTrailingZeros()",
                                  "setScale(ILjava/math/RoundingMode;)",
                                  "divide(Ljava/math/BigDecimal;Ljava/math/RoundingMode;)",
                                  "divide(Ljava/math/BigDecimal;ILjava/math/RoundingMode;)",
                                  "add(Ljava/math/BigDecimal;)", "remainder(Ljava/math/BigDecimal;)"}) {
        registry.registerMethod(decimal + "->" + signature + decimal, decimalCall);
    }
    registry.registerMethod(decimal + "->compareTo(" + decimal + ")I", decimalCall);
    registry.registerMethod(decimal + "->scale()I", decimalCall);
    registry.registerMethod(decimal + "->toString()Ljava/lang/String;", decimalCall);
    registry.registerMethod(decimal + "->toPlainString()Ljava/lang/String;", decimalCall);
    registry.registerMethod(decimal + "->doubleValue()D", decimalCall);
    const std::string type = kBigInteger;
    registry.registerMethod(type + "-><init>([B)V", invoke);
    registry.registerMethod(type + "-><init>(I[B)V", invoke);
    registry.registerMethod(type + "-><init>(Ljava/lang/String;)V", parseInteger);
    registry.registerMethod(type + "-><init>(Ljava/lang/String;I)V", parseInteger);
    registry.registerMethod(type + "-><init>(ILjava/util/Random;)V", randomInteger);
    registry.registerMethod(type + "->compareTo(" + type + ")I", invoke);
    registry.registerMethod(type + "->valueOf(J)" + type, invoke);
    registry.registerMethod(type + "->toByteArray()[B", invoke);
    registry.registerMethod(type + "->toString()Ljava/lang/String;", invoke);
    registry.registerMethod(type + "->toString(I)Ljava/lang/String;", invoke);
    for (const char* method : {"shiftLeft", "shiftRight"}) {
        registry.registerMethod(type + "->" + method + "(I)" + type, invoke);
    }
    for (const char* method : {"add", "subtract", "multiply", "and", "mod"}) {
        registry.registerMethod(type + "->" + method + '(' + type + ')' + type, invoke);
    }
}

} // namespace tvbox
