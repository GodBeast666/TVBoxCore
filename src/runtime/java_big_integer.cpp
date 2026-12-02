#include "runtime/builtin_methods.h"

#include <algorithm>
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

} // namespace

void registerBigIntegerBuiltins(BuiltinRegistry& registry) {
    const std::string type = kBigInteger;
    registry.registerMethod(type + "-><init>([B)V", invoke);
    registry.registerMethod(type + "-><init>(I[B)V", invoke);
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
