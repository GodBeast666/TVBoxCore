#include <cstdio>
#include <string>

#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "runtime/builtin_methods.h"

int main() {
    using namespace tvbox;
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const std::string owner = "Ljava/lang/String;";
    const std::string emoji = "\xF0\x9F\x99\x82";
    const auto mixed = Value::makeString("A" + emoji + "Z");
    const auto duplicate = Value::makeString(mixed.asString());
    const auto intern = [&](const Value& input) {
        return host.callMethod(owner, "intern", "()Ljava/lang/String;", {input});
    };
    if (duplicate.hasSameStringIdentity(mixed) || !intern(mixed).hasSameStringIdentity(mixed) ||
        !intern(duplicate).hasSameStringIdentity(mixed) || intern(Value::makeString("A")).hasSameStringIdentity(mixed)) {
        std::fputs("String.intern must preserve the first reference for equal text\n", stderr);
        return 1;
    }
    const auto slice = [&](const Value& value, int begin, int end) {
        return host.callMethod(owner, "substring", "(II)Ljava/lang/String;",
                               {value, Value::makeInt(begin), Value::makeInt(end)});
    };
    const auto high = slice(mixed, 1, 2);
    const auto low = slice(mixed, 2, 3);
    std::u16string high_scratch, low_scratch;
    if (slice(mixed, 1, 3).asString() != emoji || slice(mixed, 3, 4).asString() != "Z" ||
        high.stringUnits(high_scratch) != u"\xD83D" || low.stringUnits(low_scratch) != u"\xDE42" ||
        host.callMethod(owner, "substring", "(I)Ljava/lang/String;", {mixed, Value::makeInt(3)}).asString() != "Z") {
        std::fputs("String.substring did not use Java UTF-16 indices\n", stderr);
        return 1;
    }

    const auto script = Value::makeString("/*" + emoji + "*/{\"data\":{\"id\":73}};");
    const auto start = host.callMethod(owner, "indexOf", "(I)I", {script, Value::makeInt('{')});
    const auto end = host.callMethod(owner, "lastIndexOf", "(I)I", {script, Value::makeInt('}')});
    if (start.asInt() != 6 || end.asInt() != 23 ||
        slice(script, start.asInt(), end.asInt() + 1).asString() != "{\"data\":{\"id\":73}}") {
        std::fputs("String.lastIndexOf(int) did not locate the last JSON brace in UTF-16 units\n", stderr);
        return 1;
    }

    const auto repeated = Value::makeString("A" + emoji + "B" + emoji + "A");
    const auto searchBack = [&](const char* descriptor, Value target, int from) {
        return host.callMethod(owner, "lastIndexOf", descriptor, {repeated, target, Value::makeInt(from)}).asInt();
    };
    if (searchBack("(II)I", Value::makeInt(0x1f642), 5) != 4 ||
        searchBack("(II)I", Value::makeInt(0x1f642), 3) != 1 ||
        searchBack("(II)I", Value::makeInt(0xde42), 9) != 5 ||
        searchBack("(II)I", Value::makeInt('A'), -1) != -1 ||
        searchBack("(II)I", Value::makeInt(0x110000), 9) != -1 ||
        searchBack("(Ljava/lang/String;I)I", Value::makeString("A"), 5) != 0 ||
        searchBack("(Ljava/lang/String;I)I", Value::makeString(""), 99) != 7) {
        std::fputs("String.lastIndexOf overloads mishandled code points or fromIndex\n", stderr);
        return 1;
    }

    const auto forDigit = [&](int32_t digit, int32_t radix) {
        return host.callMethod("Ljava/lang/Character;", "forDigit", "(II)C",
                               {Value::makeInt(digit), Value::makeInt(radix)});
    };
    for (const int radix : {1, 2, 10, 16, 36, 37}) {
        for (int digit = -1; digit <= 37; ++digit) {
            const auto code = forDigit(digit, radix);
            const int expected = radix < 2 || radix > 36 || digit < 0 || digit >= radix ? 0 :
                "0123456789abcdefghijklmnopqrstuvwxyz"[digit];
            if (host.callFailed() || code.type != ValueType::INT || code.asInt() != expected) {
                std::fputs("Character.forDigit result differs from the Java contract\n", stderr);
                return 1;
            }
        }
    }

    const auto sample = Value::makeString("part1|part2|");
    const auto separator = Value::makeString("\\|");
    const auto strings = host.callMethod(owner, "split", "(Ljava/lang/String;I)[Ljava/lang/String;",
                                         {sample, separator, Value::makeInt(-1)});
    const auto pattern = host.callMethod("Ljava/util/regex/Pattern;", "compile",
                                         "(Ljava/lang/String;)Ljava/util/regex/Pattern;", {separator});
    const auto regex_strings = host.callMethod("Ljava/util/regex/Pattern;", "split",
                                              "(Ljava/lang/CharSequence;)[Ljava/lang/String;", {pattern, sample});
    for (const auto& result : {strings, regex_strings}) {
        const auto* array = static_cast<const JavaArray*>(result.asObject());
        if (host.callFailed() || result.isNull() || array->class_name != "[Ljava/lang/String;" ||
            array->length() < 2 || array->get(0).asString() != "part1" || array->get(1).asString() != "part2") {
            std::fputs("split did not return a populated String[]\n", stderr);
            return 1;
        }
    }

    Value object;
    if (!createBuiltinObject(host, "Ljava/util/HashMap;", object)) return 1;
    host.callMethod("Ljava/util/HashMap;", "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                    {object, Value::makeString("play_id"), Value::makeString("sample")});
    for (const std::string builder : {"Ljava/lang/StringBuilder;", "Ljava/lang/StringBuffer;"}) {
        Value receiver;
        if (!createBuiltinObject(host, builder, receiver)) return 1;
        const auto append = [&](const std::string& type, const Value& piece) {
            return host.callMethod(builder, "append", "(" + type + ")" + builder, {receiver, piece});
        };
        const auto returned = append("Ljava/lang/Object;", object);
        append("Ljava/lang/Object;", Value::makeObject(nullptr));
        append("Ljava/lang/Object;", Value::makeInt(0));
        append("Ljava/lang/Object;", Value::makeString("text"));
        append("C", Value::makeInt('!'));
        append("I", Value::makeInt(0));
        const auto result = host.callMethod(builder, "toString", "()Ljava/lang/String;", {receiver});
        if (host.callFailed() || returned.asObject() != receiver.asObject() ||
            result.asString() != "{play_id=sample}nullnulltext!0") {
            std::fprintf(stderr, "%s append(Object) or overload behavior differs: %s\n",
                         builder.c_str(), result.asString().c_str());
            return 1;
        }
    }

    // Hex decoding calls substring twice per four source units on the same Java String.
    std::string hex;
    for (int i = 0; i < 65536; ++i) hex += "78af";
    const auto long_string = Value::makeString(std::move(hex));
    for (int i = 0; i < 131072; ++i) {
        if (slice(long_string, 2 * i, 2 * i + 2).asString() != (i % 2 == 0 ? "78" : "af")) {
            std::fputs("String.substring returned an incorrect hex slice\n", stderr);
            return 1;
        }
    }
    return 0;
}
