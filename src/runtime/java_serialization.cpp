#include "runtime/builtin_methods.h"

#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace tvbox {
namespace {

constexpr char kSerializedLambda[] = "Ljava/lang/invoke/SerializedLambda;";
constexpr char kByteStream[] = "Ljava/io/ByteArrayOutputStream;";
constexpr char kObjectStream[] = "Ljava/io/ObjectOutputStream;";
constexpr char kObjectInput[] = "Ljava/io/ObjectInputStream;";
constexpr char kByteInput[] = "Ljava/io/ByteArrayInputStream;";
constexpr uint64_t kLambdaUid = 8025925345765570181ull;
constexpr auto kObjectArrayUid = static_cast<uint64_t>(-8012369246846506644ll);
constexpr auto kNumberUid = static_cast<uint64_t>(-8742448824652078965ll);
constexpr uint64_t kFirstWireHandle = 0x7e0000;
struct BoxedType {
    const char* class_name;
    int64_t uid;
    char tag;
    size_t width;
    bool number;
};
constexpr BoxedType kBoxedTypes[] = {
    {"Boolean", -3665804199014368530ll, 'Z', 1, false},
    {"Byte", -7183698231559129828ll, 'B', 1, true},
    {"Character", 3786198910865385080ll, 'C', 2, false},
    {"Short", 7515723908773894738ll, 'S', 2, true},
    {"Integer", 1360826667806852920ll, 'I', 4, true},
    {"Long", 4290774380558885855ll, 'J', 8, true},
    {"Float", -2671257302660747028ll, 'F', 4, true},
    {"Double", -9172774392245257468ll, 'D', 8, true},
};
constexpr const char* kLambdaStrings[] = {
    "functionalInterfaceClass", "functionalInterfaceMethodName", "functionalInterfaceMethodSignature",
    "implClass", "implMethodName", "implMethodSignature", "instantiatedMethodType",
};

JavaObject* objectOf(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

std::string boxedDescriptor(const BoxedType& type) {
    return std::string("Ljava/lang/") + type.class_name + ';';
}

uint64_t boxedBits(const BoxedType& type, const Value& value) {
    if (type.tag == 'F') {
        uint32_t bits;
        std::memcpy(&bits, &value.data.f, sizeof(bits));
        return bits;
    }
    if (type.tag == 'D') {
        uint64_t bits;
        std::memcpy(&bits, &value.data.d, sizeof(bits));
        return bits;
    }
    return static_cast<uint64_t>(value.asLong());
}

Value boxedValue(const BoxedType& type, uint64_t bits) {
    if (type.tag == 'Z') return Value::makeBool(bits != 0);
    if (type.tag == 'B') return Value::makeInt(static_cast<int8_t>(bits));
    if (type.tag == 'S') return Value::makeInt(static_cast<int16_t>(bits));
    if (type.tag == 'J') return Value::makeLong(static_cast<int64_t>(bits));
    if (type.tag == 'F') {
        const auto word = static_cast<uint32_t>(bits);
        float value;
        std::memcpy(&value, &word, sizeof(value));
        return Value::makeFloat(value);
    }
    if (type.tag == 'D') {
        double value;
        std::memcpy(&value, &bits, sizeof(value));
        return Value::makeDouble(value);
    }
    return Value::makeInt(static_cast<int32_t>(bits));
}

class ObjectStreamWriter {
public:
    void number(uint64_t value, size_t width) {
        for (size_t i = width; i > 0; --i) bytes.push_back(static_cast<char>(value >> ((i - 1) * 8)));
    }

    bool string(const std::string& value, bool object) {
        std::string utf;
        for (const auto code : str::utf8ToUtf16(value)) {
            if (code != 0 && code <= 0x7f) utf.push_back(static_cast<char>(code));
            else if (code <= 0x7ff) {
                utf.push_back(static_cast<char>(0xc0 | (code >> 6)));
                utf.push_back(static_cast<char>(0x80 | (code & 63)));
            } else {
                utf.push_back(static_cast<char>(0xe0 | (code >> 12)));
                utf.push_back(static_cast<char>(0x80 | ((code >> 6) & 63)));
                utf.push_back(static_cast<char>(0x80 | (code & 63)));
            }
        }
        const bool long_string = utf.size() > 0xffff;
        if (object) {
            number(long_string ? 0x7c : 0x74, 1);
            ++handles;
        }
        else if (long_string) return false;
        number(utf.size(), long_string ? 8 : 2);
        bytes += utf;
        return true;
    }

    bool classDescriptor(const std::string& name, uint64_t uid, unsigned char flags, size_t fields) {
        number(0x72, 1);
        if (!string(name, false)) return false;
        number(uid, 8);
        number(flags, 1);
        number(fields, 2);
        ++handles;
        return true;
    }

    void endClass() { number(0x7870, 2); }

    bool lambda(const JavaObject& value) {
        number(0x73, 1);
        classDescriptor("java.lang.invoke.SerializedLambda", kLambdaUid, 2, 10);
        number('I', 1);
        string("implMethodKind", false);
        field('[', "capturedArgs", "[Ljava/lang/Object;");
        field('L', "capturingClass", "Ljava/lang/Class;");
        for (const auto* name : kLambdaStrings) field('L', name, "Ljava/lang/String;");
        endClass();
        root = handles++;
        number(value.getField("implMethodKind").asInt(), 4);

        const auto* captured = dynamic_cast<JavaArray*>(objectOf(value.getField("capturedArgs")));
        const auto* capturing = objectOf(value.getField("capturingClass"));
        if (!captured || !capturing) return false;
        number(0x75, 1);
        classDescriptor("[Ljava.lang.Object;", kObjectArrayUid, 2, 0);
        endClass();
        ++handles;
        number(captured->length(), 4);
        for (const auto& entry : captured->elements) {
            if (entry.isNull()) number(0x70, 1);
            else if (entry.type == ValueType::STRING || dynamic_cast<JavaString*>(objectOf(entry))) {
                string(javaStringOf(entry), true);
            } else if (!boxed(entry)) return false;
        }

        auto class_name = capturing->getField("name").asString();
        if (class_name.size() < 3 || class_name.front() != 'L' || class_name.back() != ';') return false;
        class_name = class_name.substr(1, class_name.size() - 2);
        for (auto& ch : class_name) if (ch == '/') ch = '.';
        number(0x76, 1);
        if (!classDescriptor(class_name, 0, 0, 0)) return false;
        endClass();
        ++handles;
        for (const auto* name : kLambdaStrings) string(value.getField(name).asString(), true);
        return true;
    }

    std::string bytes;
    uint64_t handles = 0;
    uint64_t root = 0;

private:
    bool boxed(const Value& entry) {
        const auto* object = objectOf(entry);
        if (!object) return false;
        const auto type = std::find_if(std::begin(kBoxedTypes), std::end(kBoxedTypes), [&](const auto& value) {
            return object->class_name == boxedDescriptor(value);
        });
        if (type == std::end(kBoxedTypes)) return false;
        const auto value = object->getField("value");
        if (value.type == ValueType::VOID) return false;
        number(0x73, 1);
        classDescriptor(std::string("java.lang.") + type->class_name, static_cast<uint64_t>(type->uid), 2, 1);
        number(type->tag, 1);
        string("value", false);
        number(0x78, 1);
        if (type->number) {
            classDescriptor("java.lang.Number", kNumberUid, 2, 0);
            endClass();
        } else number(0x70, 1);
        ++handles;
        number(boxedBits(*type, value), type->width);
        return true;
    }

    void field(char type, const char* name, const char* descriptor) {
        number(type, 1);
        string(name, false);
        string(descriptor, true);
    }
};

class LambdaStreamReader : public JavaObject {
public:
    explicit LambdaStreamReader(JavaObject& source)
        : JavaObject("Ljava/io/ObjectInputStream;"), source_(source) {}

    bool eof() { return peek() == -1; }

    bool read(InterpreterHost& host, Value& value) {
        if (reading_) return false;
        struct ReadScope {
            bool& active;
            explicit ReadScope(bool& active) : active(active) { active = true; }
            ~ReadScope() { active = false; }
        } scope(reading_);
        while (peek() == 0x79) {
            token(0x79);
            handles_.clear();
            boxed_descriptors_.clear();
            class_descriptors_.clear();
            number_descriptor_ = 0;
        }
        if (peek() == 0x70) {
            value = Value::makeObject(nullptr);
            return token(0x70);
        }
        if (peek() == 0x74 || peek() == 0x7c) {
            std::string text;
            if (!stringObject(text)) return false;
            value = Value::makeString(text);
            return true;
        }
        if (peek() == 0x71) return reference(value);
        if (!token(0x73)) return false;
        std::string name;
        uint64_t uid;
        unsigned flags;
        size_t count;
        if (peek() == 0x71) {
            if (!classReference("java.lang.invoke.SerializedLambda")) return false;
        } else {
            const auto key = nextHandle();
            if (!startClass(name, uid, flags, count) || name != "java.lang.invoke.SerializedLambda" ||
                uid != kLambdaUid || flags != 2 || count != 10 || !field('I', "implMethodKind", {}) ||
                !field('[', "capturedArgs", "[Ljava/lang/Object;") ||
                !field('L', "capturingClass", "Ljava/lang/Class;")) return false;
            for (const auto* field_name : kLambdaStrings) {
                if (!field('L', field_name, "Ljava/lang/String;")) return false;
            }
            if (!endClass()) return false;
            class_descriptors_.emplace(key, name);
        }
        const size_t root = handles_.size();
        addHandle(); // SerializedLambda object
        const auto kind = number(4);
        if (kind < 5 || kind > 9 || !token(0x75)) return false;
        if (peek() == 0x71) {
            if (!classReference("[Ljava.lang.Object;")) return false;
        } else {
            const auto key = nextHandle();
            if (!startClass(name, uid, flags, count) || name != "[Ljava.lang.Object;" ||
                uid != kObjectArrayUid || flags != 2 || count != 0 || !endClass()) return false;
            class_descriptors_.emplace(key, name);
        }
        addHandle(); // capturedArgs array
        const auto size = number(4);
        if (size > 255) return false;
        std::vector<Value> captured;
        for (size_t i = 0; i < size; ++i) {
            if (peek() == 0x70) {
                token(0x70);
                captured.push_back(Value::makeObject(nullptr));
            } else if (peek() == 0x73 || peek() == 0x71) {
                Value object;
                if (!capture(host, object)) return false;
                captured.push_back(std::move(object));
            } else {
                std::string text;
                if (!stringObject(text)) return false;
                captured.push_back(Value::makeString(text));
            }
        }
        Value capturing;
        if (peek() == 0x71) {
            if (!reference(capturing) || !objectOf(capturing) || objectOf(capturing)->class_name != "Ljava/lang/Class;") return false;
        } else {
            if (!token(0x76)) return false;
            if (peek() == 0x71) {
                token(0x71);
                const auto descriptor = class_descriptors_.find(number(4));
                if (descriptor == class_descriptors_.end()) return false;
                name = descriptor->second;
            } else {
                const auto key = nextHandle();
                if (!startClass(name, uid, flags, count) || name.empty() ||
                    uid != 0 || flags != 0 || count != 0 || !endClass()) return false;
                class_descriptors_.emplace(key, name);
            }
            for (auto& ch : name) if (ch == '.') ch = '/';
            auto* cls = host.newObject("Ljava/lang/Class;");
            cls->setField("name", Value::makeString('L' + name + ';'));
            capturing = Value::makeObject(cls);
            handles_.push_back(capturing);
        }
        std::vector<Value> metadata;
        for (size_t i = 0; i < std::size(kLambdaStrings); ++i) {
            std::string text;
            if (!stringObject(text)) return false;
            metadata.push_back(Value::makeString(text));
        }
        if (!valid_) return false;
        auto* lambda = host.newObject(kSerializedLambda);
        auto* args = host.newArray(ValueType::OBJECT, 0);
        args->class_name = "[Ljava/lang/Object;";
        args->elements = std::move(captured);
        lambda->setField("implMethodKind", Value::makeInt(static_cast<int32_t>(kind)));
        lambda->setField("capturedArgs", Value::makeObject(args));
        lambda->setField("capturingClass", capturing);
        for (size_t i = 0; i < metadata.size(); ++i) lambda->setField(kLambdaStrings[i], metadata[i]);
        value = host.restoreSerializedLambda(Value::makeObject(lambda));
        handles_[root] = value;
        return true;
    }

private:
    uint64_t number(size_t width) {
        uint64_t value = 0;
        for (size_t i = 0; i < width; ++i) {
            const auto byte = peek();
            if (byte < 0) {
                valid_ = false;
                return 0;
            }
            lookahead_ = kNoLookahead;
            value = (value << 8) | static_cast<uint8_t>(byte);
        }
        return value;
    }

    int peek() {
        if (lookahead_ == kNoLookahead) lookahead_ = readByteArrayInputStream(&source_);
        return lookahead_;
    }
    bool token(unsigned char tag) { return number(1) == tag && valid_; }

    bool utf(uint64_t length, std::string& output) {
        const auto remaining = source_.getField("count").asLong() - source_.getField("pos").asLong();
        if (!valid_ || length > static_cast<uint64_t>(std::max<int64_t>(0, remaining))) return false;
        std::u16string units;
        while (length != 0) {
            --length;
            const auto lead = number(1);
            if (lead > 0 && lead < 0x80) {
                units.push_back(static_cast<char16_t>(lead));
                continue;
            }
            const size_t tail = (lead & 0xe0) == 0xc0 ? 1 : (lead & 0xf0) == 0xe0 ? 2 : 0;
            if (tail == 0 || tail > length) return false;
            length -= tail;
            auto code = lead & (tail == 1 ? 0x1f : 0xf);
            for (size_t i = 0; i < tail; ++i) {
                const auto byte = number(1);
                if ((byte & 0xc0) != 0x80) return false;
                code = (code << 6) | (byte & 0x3f);
            }
            if ((tail == 1 && code > 0 && code < 0x80) || (tail == 2 && code < 0x800)) return false;
            units.push_back(static_cast<char16_t>(code));
        }
        output = str::utf16ToUtf8(units);
        return valid_;
    }

    bool stringObject(std::string& output) {
        const auto tag = number(1);
        if (tag == 0x71) {
            const auto key = number(4);
            if (key < kFirstWireHandle || key >= nextHandle()) return false;
            const auto& handle = handles_[key - kFirstWireHandle];
            if (handle.type != ValueType::STRING) return false;
            output = handle.stringValue();
            return true;
        }
        if (tag != 0x74 && tag != 0x7c) return false;
        if (!utf(number(tag == 0x74 ? 2 : 8), output)) return false;
        handles_.push_back(Value::makeString(output));
        return true;
    }

    bool capture(InterpreterHost& host, Value& value) {
        if (peek() == 0x71) return reference(value);
        if (!token(0x73)) return false;
        const BoxedType* type = nullptr;
        if (peek() == 0x71) {
            token(0x71);
            const auto key = number(4);
            const auto descriptor = boxed_descriptors_.find(key);
            if (descriptor == boxed_descriptors_.end()) return false;
            type = descriptor->second;
        } else {
            const auto key = nextHandle();
            std::string name;
            uint64_t uid;
            unsigned flags;
            size_t count;
            if (!startClass(name, uid, flags, count) || flags != 2 || count != 1) return false;
            for (const auto& candidate : kBoxedTypes) {
                if (name == std::string("java.lang.") + candidate.class_name &&
                    uid == static_cast<uint64_t>(candidate.uid)) type = &candidate;
            }
            if (!type || !field(type->tag, "value", {}) || !token(0x78)) return false;
            if (type->number) {
                if (peek() == 0x71) {
                    token(0x71);
                    if (number(4) != number_descriptor_) return false;
                } else {
                    number_descriptor_ = nextHandle();
                    if (!startClass(name, uid, flags, count) || name != "java.lang.Number" ||
                        uid != kNumberUid || flags != 2 || count != 0 || !endClass()) return false;
                }
            } else if (!token(0x70)) return false;
            boxed_descriptors_.emplace(key, type);
        }
        const auto bits = number(type->width);
        if (!valid_) return false;
        auto* object = host.newObject(boxedDescriptor(*type));
        if (!object) return false;
        object->setField("value", boxedValue(*type, bits));
        value = Value::makeObject(object);
        handles_.push_back(value);
        return true;
    }

    bool startClass(std::string& name, uint64_t& uid, unsigned& flags, size_t& fields) {
        if (!token(0x72) || !utf(number(2), name)) return false;
        uid = number(8);
        flags = static_cast<unsigned>(number(1));
        fields = static_cast<size_t>(number(2));
        addHandle();
        return valid_;
    }

    bool field(char type, const char* name, std::string_view descriptor) {
        std::string text;
        if (!token(type) || !utf(number(2), text) || text != name) return false;
        return descriptor.empty() || (stringObject(text) && text == descriptor);
    }

    bool endClass() { return token(0x78) && token(0x70); }
    void addHandle() { handles_.emplace_back(); }
    uint64_t nextHandle() const { return kFirstWireHandle + handles_.size(); }

    bool reference(Value& value) {
        if (!token(0x71)) return false;
        const auto key = number(4);
        if (key < kFirstWireHandle || key >= nextHandle()) return false;
        value = handles_[key - kFirstWireHandle];
        return value.type == ValueType::STRING || objectOf(value) != nullptr;
    }

    bool classReference(std::string_view expected) {
        if (!token(0x71)) return false;
        const auto descriptor = class_descriptors_.find(number(4));
        return descriptor != class_descriptors_.end() && descriptor->second == expected;
    }

    static constexpr int kNoLookahead = -2;
    JavaObject& source_;
    int lookahead_ = kNoLookahead;
    bool valid_ = true;
    bool reading_ = false;
    std::vector<Value> handles_;
    uint64_t number_descriptor_ = 0;
    std::unordered_map<uint64_t, const BoxedType*> boxed_descriptors_;
    std::unordered_map<uint64_t, std::string> class_descriptors_;
};

class LambdaStreamWriterState : public JavaObject {
public:
    explicit LambdaStreamWriterState(JavaArray& output) : JavaObject(kObjectStream), output(output) {}
    JavaArray& output;
    uint64_t next_handle = kFirstWireHandle;
    std::unordered_map<const JavaObject*, uint64_t> lambdas;
};

void append(JavaArray& output, const std::string& bytes) {
    output.elements.reserve(output.length() + bytes.size());
    for (const char byte : bytes) output.elements.push_back(Value::makeInt(static_cast<int8_t>(byte)));
}

} // namespace

void registerSerializationBuiltins(BuiltinRegistry& registry) {
    registry.registerMethod(std::string(kObjectInput) + "-><init>(Ljava/io/InputStream;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = objectOf(args[0]);
            auto* source = objectOf(args[1]);
            if (!source || source->class_name != kByteInput) {
                host.throwException(source ? "Ljava/io/IOException;" : "Ljava/lang/NullPointerException;",
                                    "Expected ByteArrayInputStream source");
                return Value();
            }
            for (int expected : {0xac, 0xed, 0, 5}) {
                if (readByteArrayInputStream(source) != expected) {
                    host.throwException("Ljava/io/StreamCorruptedException;", "Invalid Java stream header");
                    return Value();
                }
            }
            auto* reader = host.heap().create<LambdaStreamReader>(*source);
            if (!reader) {
                host.throwException("Ljava/lang/OutOfMemoryError;", "ObjectInputStream allocation");
                return Value();
            }
            stream->setField("reader", Value::makeObject(reader));
            return Value();
        });
    registry.registerMethod(std::string(kObjectInput) + "->readObject()Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = objectOf(args[0]);
            auto* reader = dynamic_cast<LambdaStreamReader*>(objectOf(stream->getField("reader")));
            if (!reader) {
                host.throwException("Ljava/io/IOException;", "ObjectInputStream has no source");
                return Value();
            }
            if (reader->eof()) {
                host.throwException("Ljava/io/EOFException;", "No serialized object available");
                return Value();
            }
            Value value;
            if (!reader->read(host, value)) {
                host.throwException("Ljava/io/StreamCorruptedException;", "Unsupported or invalid SerializedLambda stream");
                return Value();
            }
            return value;
        });
    registry.registerMethod(kObjectInput, "close",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod(std::string(kObjectStream) + "-><init>(Ljava/io/OutputStream;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = objectOf(args[0]);
            auto* destination = objectOf(args[1]);
            auto* buffer = destination && destination->class_name == kByteStream
                ? dynamic_cast<JavaArray*>(objectOf(destination->getField("buf"))) : nullptr;
            if (!buffer) {
                host.throwException(destination ? "Ljava/io/IOException;" : "Ljava/lang/NullPointerException;",
                                    "Expected ByteArrayOutputStream destination");
                return Value();
            }
            auto* state = host.heap().create<LambdaStreamWriterState>(*buffer);
            if (!state) {
                host.throwException("Ljava/lang/OutOfMemoryError;", "ObjectOutputStream allocation");
                return Value();
            }
            append(*buffer, std::string("\xac\xed\x00\x05", 4));
            stream->setField("writer", Value::makeObject(state));
            return Value();
        });
    registry.registerMethod(std::string(kObjectStream) + "->writeObject(Ljava/lang/Object;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = objectOf(args[0]);
            auto* state = dynamic_cast<LambdaStreamWriterState*>(objectOf(stream->getField("writer")));
            if (!state) {
                host.throwException("Ljava/io/IOException;", "ObjectOutputStream has no destination");
                return Value();
            }
            const auto& input = args[1];
            ObjectStreamWriter writer;
            if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                writer.number(0x70, 1);
            } else if (input.type == ValueType::STRING || dynamic_cast<JavaString*>(objectOf(input))) {
                writer.string(javaStringOf(input), true);
            } else if (const auto previous = state->lambdas.find(objectOf(input)); previous != state->lambdas.end()) {
                writer.number(0x71, 1);
                writer.number(previous->second, 4);
            } else {
                const auto replacement = host.serializedLambda(input);
                const auto* serialized = objectOf(replacement);
                if (!serialized || serialized->class_name != kSerializedLambda || !writer.lambda(*serialized)) {
                    host.throwException("Ljava/io/NotSerializableException;", "Unsupported object or lambda capture");
                    return Value();
                }
                state->lambdas.emplace(objectOf(input), state->next_handle + writer.root);
            }
            append(state->output, writer.bytes);
            state->next_handle += writer.handles;
            return Value();
        });
    registry.registerMethod(std::string(kObjectStream) + "->reset()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* stream = objectOf(args[0]);
            auto* state = dynamic_cast<LambdaStreamWriterState*>(objectOf(stream->getField("writer")));
            if (!state) {
                host.throwException("Ljava/io/IOException;", "ObjectOutputStream has no destination");
                return Value();
            }
            append(state->output, std::string(1, '\x79'));
            state->next_handle = kFirstWireHandle;
            state->lambdas.clear();
            return Value();
        });
    for (const char* name : {"close", "flush"}) {
        registry.registerMethod(kObjectStream, name,
            [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    }
}

} // namespace tvbox
