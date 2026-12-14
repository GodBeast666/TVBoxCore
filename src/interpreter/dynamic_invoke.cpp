#include <typeinfo>
#include "interpreter/bytecode_interpreter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <string_view>

#include "runtime/java_string.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {

constexpr auto kHandle = "Ljava/lang/invoke/MethodHandle;";
constexpr auto kMethodType = "Ljava/lang/invoke/MethodType;";
constexpr auto kConstantCallSite = "Ljava/lang/invoke/ConstantCallSite;";
constexpr auto kMutableCallSite = "Ljava/lang/invoke/MutableCallSite;";
constexpr auto kVolatileCallSite = "Ljava/lang/invoke/VolatileCallSite;";
constexpr auto kCallSite = "Ljava/lang/invoke/CallSite;";
constexpr auto kVarHandle = "Ljava/lang/invoke/VarHandle;";
constexpr auto kLookup = "Ljava/lang/invoke/MethodHandles$Lookup;";
constexpr auto kHandles = "Ljava/lang/invoke/MethodHandles;";
constexpr auto kByteOrder = "Ljava/nio/ByteOrder;";
constexpr auto kByteBuffer = "Ljava/nio/ByteBuffer;";
constexpr auto kSerializedLambda = "Ljava/lang/invoke/SerializedLambda;";
constexpr auto kWrongType = "Ljava/lang/invoke/WrongMethodTypeException;";
constexpr auto kBootstrapError = "Ljava/lang/BootstrapMethodError;";
constexpr size_t kMaxBufferCapacity = 16 * 1024 * 1024;
enum LookupMode { Public = 1, Private = 2, Protected = 4, Package = 8, Module = 16,
                  Unconditional = 32, Original = 64 };
constexpr int kFullLookup = Public | Private | Protected | Package | Module | Original;

class MethodHandleObject : public JavaObject {
public:
    MethodHandleObject(const DexFile& dex, DexMethodHandle handle, MethodPrototype prototype)
        : JavaObject(kHandle), dex(&dex), handle(handle), prototype(std::move(prototype)) {}
    MethodHandleObject(MethodPrototype prototype, std::function<Value(const std::vector<Value>&)> call)
        : JavaObject(kHandle), prototype(std::move(prototype)), call(std::move(call)) {}

    const DexFile* dex = nullptr;
    DexMethodHandle handle{};
    MethodPrototype prototype;
    std::function<Value(const std::vector<Value>&)> call;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        if (call) return false;  // closures may capture references
        return typeid(*this) == typeid(MethodHandleObject);
    }
};

class MethodTypeObject : public JavaObject {
public:
    explicit MethodTypeObject(MethodPrototype prototype)
        : JavaObject(kMethodType), prototype(std::move(prototype)) {}
    MethodPrototype prototype;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(MethodTypeObject);
    }
};

class LambdaObject : public JavaObject {
public:
    explicit LambdaObject(const DexCallSite& site)
        : JavaObject(site.prototype.return_type), name(site.name), capture_types(site.prototype.parameters) {
        lambda_object = true;
    }

    std::string name;
    std::vector<std::string> capture_types;
    MethodPrototype erased;
    std::vector<MethodPrototype> bridges;
    std::vector<std::string> markers;
    MethodPrototype instantiated;
    std::vector<Value> captured;
    Value target;
    std::string capturing_class;
    bool serializable = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto& value : captured) tracer.visit(value);
        tracer.visit(target);
        return typeid(*this) == typeid(LambdaObject);
    }
};

class VarHandleObject : public JavaObject {
public:
    VarHandleObject(std::string owner, std::string name, std::string type, bool is_static, bool read_only)
        : JavaObject(kVarHandle), owner(std::move(owner)), name(std::move(name)), type(std::move(type)),
          is_static(is_static), read_only(read_only) {}
    std::string owner, name, type;
    bool is_static, read_only;
    bool exact = false;
    enum class View { None, BigEndian, LittleEndian };
    View view = View::None;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(VarHandleObject);
    }
};

struct BufferBytes {
    JavaArray* array = nullptr;
    std::shared_ptr<std::vector<uint8_t>> native;

    size_t size() const { return array ? array->length() : native->size(); }

    uint8_t get(size_t index) const {
        return array ? static_cast<uint8_t>(array->get(index).asInt()) : (*native)[index];
    }

    void set(size_t index, uint8_t byte) const {
        if (array) array->set(index, Value::makeInt(static_cast<int8_t>(byte)));
        else (*native)[index] = byte;
    }
};

class ByteBufferObject : public JavaObject {
public:
    explicit ByteBufferObject(BufferBytes bytes)
        : JavaObject(kByteBuffer), bytes(std::move(bytes)), capacity(this->bytes.size()), limit(capacity) {}
    BufferBytes bytes;
    size_t offset = 0;
    size_t capacity, limit;
    size_t position = 0;
    bool read_only = false;
    bool little = false;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(bytes.array);
        return typeid(*this) == typeid(ByteBufferObject);
    }
};

Value readView(const BufferBytes& bytes, size_t offset, size_t width, bool little, const std::string& type) {
    uint64_t bits = 0;
    for (size_t i = 0; i < width; ++i) {
        const size_t shift = (little ? i : width - 1 - i) * 8;
        bits |= static_cast<uint64_t>(bytes.get(offset + i)) << shift;
    }
    if (type == "J") return Value::makeLong(static_cast<int64_t>(bits));
    if (type == "C") return Value::makeInt(static_cast<uint16_t>(bits));
    if (type == "S") return Value::makeInt(static_cast<int16_t>(bits));
    if (type == "D") {
        double number;
        std::memcpy(&number, &bits, sizeof(number));
        return Value::makeDouble(number);
    }
    if (type == "F") {
        const auto word = static_cast<uint32_t>(bits);
        float number;
        std::memcpy(&number, &word, sizeof(number));
        return Value::makeFloat(number);
    }
    return Value::makeInt(static_cast<int32_t>(bits));
}

void writeView(const BufferBytes& bytes, size_t offset, size_t width, bool little,
               const std::string& type, const Value& value) {
    uint64_t bits;
    if (type == "F") {
        uint32_t word;
        std::memcpy(&word, &value.data.f, sizeof(word));
        bits = word;
    } else if (type == "D") {
        std::memcpy(&bits, &value.data.d, sizeof(bits));
    } else {
        bits = static_cast<uint64_t>(value.asLong());
    }
    for (size_t i = 0; i < width; ++i) {
        const size_t shift = (little ? i : width - 1 - i) * 8;
        bytes.set(offset + i, static_cast<uint8_t>(bits >> shift));
    }
}

bool callSiteClass(const std::string& type) {
    return type == kConstantCallSite || type == kMutableCallSite || type == kVolatileCallSite;
}

const MethodHandleObject* handleOf(const Value& value) {
    return dynamic_cast<const MethodHandleObject*>(static_cast<const JavaObject*>(value.asObject()));
}

const MethodTypeObject* typeOf(const Value& value) {
    return dynamic_cast<const MethodTypeObject*>(static_cast<const JavaObject*>(value.asObject()));
}

std::string classDescriptor(const Value& value) {
    const auto* cls = static_cast<const JavaObject*>(value.asObject());
    return cls && cls->class_name == "Ljava/lang/Class;" ? cls->getField("name").asString() : "";
}

std::string_view packageOf(std::string_view descriptor) {
    const auto slash = descriptor.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : descriptor.substr(0, slash);
}

std::string internalName(const std::string& descriptor) {
    return descriptor.size() >= 2 && descriptor.front() == 'L' && descriptor.back() == ';'
        ? descriptor.substr(1, descriptor.size() - 2) : descriptor;
}

constexpr const char* primitives[] = {"Z", "B", "S", "C", "I", "J", "F", "D"};

bool reference(const std::string& type) {
    return !type.empty() && (type[0] == 'L' || type[0] == '[');
}

const char* boxType(const std::string& type) {
    if (type == "Z") return "Ljava/lang/Boolean;";
    if (type == "B") return "Ljava/lang/Byte;";
    if (type == "S") return "Ljava/lang/Short;";
    if (type == "C") return "Ljava/lang/Character;";
    if (type == "I") return "Ljava/lang/Integer;";
    if (type == "J") return "Ljava/lang/Long;";
    if (type == "F") return "Ljava/lang/Float;";
    if (type == "D") return "Ljava/lang/Double;";
    return "";
}

bool widening(const std::string& from, const std::string& to) {
    if (from == to) return true;
    if (from.size() != 1 || to.size() != 1) return false;
    const auto position = std::string("BSIJFD").find(from);
    const auto target = std::string("BSIJFD").find(to);
    if (target == std::string::npos) return false;
    return from == "C" ? target >= 2 : position != std::string::npos && position < target;
}

Value fieldValue(const std::string& type, const Value& value) {
    if (value.type != ValueType::VOID) return value;
    if (reference(type)) return Value::makeObject(nullptr);
    if (type == "J") return Value::makeLong(0);
    if (type == "F") return Value::makeFloat(0);
    if (type == "D") return Value::makeDouble(0);
    if (type == "Z") return Value::makeBool(false);
    return Value::makeInt(0);
}

std::string primitiveTypeOf(const Value& value) {
    switch (value.type) {
        case ValueType::BOOLEAN: return "Z";
        case ValueType::BYTE: return "B";
        case ValueType::CHAR: return "C";
        case ValueType::SHORT: return "S";
        case ValueType::INT: return value.asInt() == 0 ? "" : "I";
        case ValueType::LONG: return "J";
        case ValueType::FLOAT: return "F";
        case ValueType::DOUBLE: return "D";
        default: return "";
    }
}

float floatValue(const Value& value) {
    if (value.type == ValueType::FLOAT) return value.data.f;
    float result;
    std::memcpy(&result, &value.data.i, sizeof(result));
    return result;
}

double doubleValue(const Value& value) {
    if (value.type == ValueType::DOUBLE) return value.data.d;
    double result;
    std::memcpy(&result, &value.data.j, sizeof(result));
    return result;
}

std::string concatValue(const Value& value, const std::string& type) {
    if (type == "Z") return value.asBool() ? "true" : "false";
    if (type == "C") return str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(value.asInt())));
    if (type == "B") return std::to_string(static_cast<int8_t>(value.asInt()));
    if (type == "S") return std::to_string(static_cast<int16_t>(value.asInt()));
    if (type == "I") return std::to_string(value.asInt());
    if (type == "J") return std::to_string(value.asLong());
    if (type == "F" || (type.empty() && value.type == ValueType::FLOAT)) {
        const float number = floatValue(value);
        return number == 0 && std::signbit(number) ? "-0.0" : str::formatFloat(number);
    }
    if (type == "D" || (type.empty() && value.type == ValueType::DOUBLE)) {
        const double number = doubleValue(value);
        return number == 0 && std::signbit(number) ? "-0.0" : str::formatDouble(number);
    }
    if (value.isNull() || (reference(type) && value.type == ValueType::INT && value.asInt() == 0)) {
        return "null";
    }
    return javaStringOf(value);
}

} // namespace

Value BytecodeInterpreter::byteOrder(bool little) {
    auto& value = staticField(kByteOrder, little ? "LITTLE_ENDIAN" : "BIG_ENDIAN");
    if (value.type == ValueType::VOID) {
        auto* order = newObject(kByteOrder);
        order->setField("little", Value::makeBool(little));
        value = Value::makeObject(order);
    }
    return value;
}

Value BytecodeInterpreter::primitiveClass(const std::string& wrapper) {
    std::string type = wrapper == "Ljava/lang/Void;" ? "V" : "";
    for (const auto* primitive : primitives) {
        if (wrapper == boxType(primitive)) type = primitive;
    }
    if (type.empty()) return Value();
    return classObject(type);
}

bool BytecodeInterpreter::dynamicInstanceOf(const Value& value, const std::string& type,
                                            JavaObject* target_loader) {
    auto* object = asJavaObject(value);
    if (target_loader == nullptr) {
        if (const auto* frame = stack().current()) target_loader = frame->defining_loader;
    }
    const auto* lambda_candidate = asJavaObject(value);
    if (const auto* lambda = lambda_candidate != nullptr && lambda_candidate->lambda_object
            ? dynamic_cast<const LambdaObject*>(lambda_candidate) : nullptr) {
        for (const auto& marker : lambda->markers) {
            JavaObject marker_object(marker);
            marker_object.defining_loader = lambda->defining_loader;
            if (dynamicInstanceOf(Value::makeObject(&marker_object), type, target_loader)) return true;
        }
    }
    const auto& actual = classNameOf(value);
    if (actual.empty()) return false;
    if (target_loader == nullptr && object != nullptr) target_loader = object->defining_loader;
    const bool array_type = !actual.empty() && actual.front() == '[';
    if (array_type && !type.empty() && type.front() == '[') {
        // Primitive component on either side: identity decides, as in the general branch below.
        if (actual.size() == 2 || type.size() == 2) return actual.size() > 1 && type.size() > 1 && actual == type;
        const auto actual_component = actual.substr(1);
        const auto target_component = type.substr(1);
        if (actual_component.empty() || target_component.empty()) return false;
        if (actual_component.size() == 1 || target_component.size() == 1) {
            return actual == type;
        }
        JavaObject component_object(actual_component);
        component_object.defining_loader = object->defining_loader;
        return dynamicInstanceOf(Value::makeObject(&component_object), target_component, target_loader);
    }

    const auto* actual_definition = dex_bundle_.findClass(actual);
    const auto* target_definition = dex_bundle_.findClass(type);
    if (actual_definition == nullptr || target_definition == nullptr) {
        return dynamicTypeMatches(actual, type);
    }

    auto* actual_loader = object->defining_loader;
    if (actual_loader == nullptr) return false;
    auto* target_defining_loader = loaderForClassName(type, target_loader);
    if (execution().exception_pending || target_defining_loader == nullptr) return false;
    // First step of the walk below, without allocating its state.
    if (actual == type) return actual_loader == target_defining_loader;

    std::unordered_set<std::string> visited;
    std::function<bool(const std::string&, JavaObject*)> assignable =
        [&](const std::string& current, JavaObject* current_loader) {
            if (current == type) return current_loader == target_defining_loader;
            const std::string state = std::to_string(reinterpret_cast<uintptr_t>(current_loader)) + current;
            if (!visited.insert(state).second) return false;
            const auto* definition = dex_bundle_.findClass(current);
            if (definition == nullptr) return dynamicTypeMatches(current, type);
            const auto check_parent = [&](const std::string& parent) {
                if (parent.empty()) return false;
                auto* parent_loader = loaderForClassName(parent, current_loader);
                if (execution().exception_pending) return false;
                if (parent_loader == nullptr) parent_loader = current_loader;
                return assignable(parent, parent_loader);
            };
            if (check_parent(definition->super_name)) return true;
            return std::any_of(definition->interfaces.begin(), definition->interfaces.end(), check_parent);
        };
    return assignable(actual, actual_loader);
}

Value BytecodeInterpreter::serializedLambda(const Value& value) {
    const auto* lambda = dynamic_cast<const LambdaObject*>(asJavaObject(value));
    if (!lambda || !lambda->serializable) return Value();
    const auto* handle = handleOf(lambda->target);
    if (!handle || !handle->dex) return Value();
    const auto* method = handle->dex->getMethod(handle->handle.index);
    if (!method) return Value();
    int kind = 0;
    switch (handle->handle.kind) {
        case MethodHandleKind::Instance: kind = 5; break;
        case MethodHandleKind::Static: kind = 6; break;
        case MethodHandleKind::Direct: kind = 7; break;
        case MethodHandleKind::Constructor: kind = 8; break;
        case MethodHandleKind::Interface: kind = 9; break;
        default: return Value();
    }
    auto* result = newObject(kSerializedLambda);
    result->setField("capturingClass", classObject(lambda->capturing_class, lambda->defining_loader));
    result->setField("capturingLoader", Value::makeObject(lambda->defining_loader));
    result->setField("functionalInterfaceClass", Value::makeString(internalName(lambda->class_name)));
    result->setField("functionalInterfaceMethodName", Value::makeString(lambda->name));
    result->setField("functionalInterfaceMethodSignature", Value::makeString(lambda->erased.descriptor()));
    result->setField("implClass", Value::makeString(internalName(method->class_name)));
    result->setField("implMethodKind", Value::makeInt(kind));
    result->setField("implMethodName", Value::makeString(method->name));
    result->setField("implMethodSignature", Value::makeString(method->descriptor));
    result->setField("instantiatedMethodType", Value::makeString(lambda->instantiated.descriptor()));
    auto* captured = newArray(ValueType::OBJECT, lambda->captured.size());
    captured->class_name = "[Ljava/lang/Object;";
    for (size_t i = 0; i < lambda->captured.size(); ++i) {
        const auto& type = lambda->capture_types[i];
        Value boxed;
        if (!adaptDynamicValue(lambda->captured[i], type, "Ljava/lang/Object;", boxed)) return Value();
        captured->elements[i] = std::move(boxed);
    }
    result->setField("capturedArgs", Value::makeObject(captured));
    return Value::makeObject(result);
}

Value BytecodeInterpreter::restoreSerializedLambda(const Value& value) {
    const auto* lambda = asJavaObject(value);
    if (!lambda || lambda->class_name != kSerializedLambda) return Value();
    const auto name = classDescriptor(lambda->getField("capturingClass"));
    const auto method = dex_bundle_.declaredMethod(name, "$deserializeLambda$",
        "(Ljava/lang/invoke/SerializedLambda;)Ljava/lang/Object;");
    if (!method || !method.method->is_static || !method.method->hasCode()) {
        throwException("Ljava/io/InvalidObjectException;", "Lambda deserializer missing in DEX bundle");
        return Value();
    }
    return invoke(method, {value}, asJavaObject(lambda->getField("capturingLoader")));
}

void BytecodeInterpreter::dynamicError(const CallFrame& frame, const DecodedInstruction& insn,
                                       const std::string& message) {
    setError(dex_bundle_.entryName(*frame.dex) + " " + frame.method->class_name + "->" +
             frame.method->name + frame.method->descriptor + " @ " + std::to_string(insn.pc) +
             " " + InstructionDecoder::opcodeName(insn.opcode) + ": " + message);
}

bool BytecodeInterpreter::readDynamicArguments(const DecodedInstruction& insn, const CallFrame& frame,
                                                const MethodPrototype& prototype, bool receiver,
                                                std::vector<Value>& args) {
    const bool range = insn.format == kFmt3rc || insn.format == kFmt4rcc;
    if (!range && insn.arg_count > 5) return false;
    size_t slot = 0;
    const auto read = [&](bool wide) {
        const size_t width = wide ? 2 : 1;
        if (slot + width > insn.arg_count) return false;
        const uint32_t reg = range ? static_cast<uint32_t>(insn.first_reg + slot) : insn.arg_regs[slot];
        if (!frame.validRegister(reg) || (wide && (!frame.validRegister(reg + 1) ||
            (!range && insn.arg_regs[slot + 1] != reg + 1)))) return false;
        args.push_back(frame.reg(reg));
        slot += width;
        return true;
    };
    if (receiver && !read(false)) return false;
    for (const auto& type : prototype.parameters) {
        if (!read(type == "J" || type == "D")) return false;
    }
    return slot == insn.arg_count;
}

Value BytecodeInterpreter::makeMethodType(MethodPrototype prototype) {
    return Value::makeObject(heap_.create<MethodTypeObject>(std::move(prototype)));
}

Value BytecodeInterpreter::makeMethodHandle(const DexFile& dex, uint32_t index) {
    DexMethodHandle handle{};
    if (!dex.getMethodHandle(index, handle)) return Value::makeObject(nullptr);
    return makeMethodHandle(dex, handle);
}

Value BytecodeInterpreter::makeMethodHandle(const DexFile& dex, DexMethodHandle handle) {
    MethodPrototype prototype;
    if (handle.kind < MethodHandleKind::Static) {
        const auto owner = dex.getFieldClassName(handle.index);
        const auto type = dex.getFieldType(handle.index);
        if (owner.empty() || type.empty()) return Value::makeObject(nullptr);
        if (handle.kind == MethodHandleKind::InstanceGet || handle.kind == MethodHandleKind::InstancePut) {
            prototype.parameters.push_back(owner);
        }
        const bool put = handle.kind == MethodHandleKind::StaticPut || handle.kind == MethodHandleKind::InstancePut;
        if (put) prototype.parameters.push_back(type);
        prototype.return_type = put ? "V" : type;
    } else {
        const auto* method = dex.getMethod(handle.index);
        if (method == nullptr) return Value::makeObject(nullptr);
        prototype = {method->parameter_types, method->return_type};
        if (handle.kind == MethodHandleKind::Constructor) {
            prototype.return_type = method->class_name;
        } else if (handle.kind != MethodHandleKind::Static) {
            prototype.parameters.insert(prototype.parameters.begin(), method->class_name);
        }
    }
    auto* object = heap_.create<MethodHandleObject>(dex, handle, std::move(prototype));
    std::string owner;
    if (handle.kind < MethodHandleKind::Static) {
        owner = dex.getFieldClassName(handle.index);
    } else if (const auto* method = dex.getMethod(handle.index)) {
        owner = method->class_name;
    }
    if (dex_bundle_.findClass(owner) != nullptr) {
        object->defining_loader = loaderForClassName(owner, currentClassLoader());
        if (object->defining_loader == nullptr && !execution().exception_pending) {
            object->defining_loader = currentClassLoader();
        }
    }
    return Value::makeObject(object);
}

Value BytecodeInterpreter::constantValue(const DexFile& dex, const DexConstant& constant,
                                         JavaObject* initiating_loader) {
    const auto index = static_cast<uint32_t>(constant.bits);
    switch (constant.kind) {
        case DexConstantKind::String: return internString(Value::makeString(dex.getString(index)));
        case DexConstantKind::Null: return Value::makeObject(nullptr);
        case DexConstantKind::Boolean: return Value::makeBool(constant.bits != 0);
        case DexConstantKind::Long: return Value::makeLong(static_cast<int64_t>(constant.bits));
        case DexConstantKind::Float: {
            float number;
            std::memcpy(&number, &index, sizeof(number));
            return Value::makeFloat(number);
        }
        case DexConstantKind::Double: {
            double number;
            std::memcpy(&number, &constant.bits, sizeof(number));
            return Value::makeDouble(number);
        }
        case DexConstantKind::MethodHandle: return makeMethodHandle(dex, index);
        case DexConstantKind::MethodType: {
            MethodPrototype prototype;
            return dex.getPrototype(index, prototype) ? makeMethodType(std::move(prototype)) : Value();
        }
        case DexConstantKind::Type:
            return classObjectFromLoader(dex.getType(index),
                initiating_loader != nullptr ? initiating_loader : currentClassLoader());
        default: return Value::makeInt(static_cast<int32_t>(index));
    }
}

bool BytecodeInterpreter::dynamicTypeMatches(const std::string& from, const std::string& to) const {
    if (dex_bundle_.isAssignable(from, to)) return true;
    if (from.empty()) return false;
    if ((from == "Ljava/util/concurrent/ExecutorService;" && to == "Ljava/util/concurrent/Executor;") ||
        (from == "Ljava/util/concurrent/ExecutorCompletionService;" && to == "Ljava/util/concurrent/CompletionService;") ||
        (from == "Ljava/util/concurrent/FutureTask;" && to == "Ljava/util/concurrent/Future;") ||
        (from == "Ljava/util/concurrent/ScheduledExecutorService;" &&
         (to == "Ljava/util/concurrent/ExecutorService;" || to == "Ljava/util/concurrent/Executor;")) ||
        (from == "Ljava/util/concurrent/ScheduledFuture;" &&
         (to == "Ljava/util/concurrent/Future;" || to == "Ljava/util/concurrent/Delayed;" ||
          to == "Ljava/lang/Comparable;"))) {
        return true;
    }
    if (from == "Ljavax/crypto/spec/SecretKeySpec;" &&
        (to == "Ljavax/crypto/SecretKey;" || to == "Ljava/security/Key;" ||
         to == "Ljava/io/Serializable;" || to == "Ljavax/security/auth/Destroyable;")) {
        return true;
    }
    if (from == "Ljavax/crypto/spec/IvParameterSpec;" &&
        (to == "Ljava/security/spec/AlgorithmParameterSpec;" ||
         to == "Ljava/io/Serializable;")) {
        return true;
    }
    const auto builtin_superclass = [](const std::string& type) -> const char* {
        if (type == "Landroid/widget/FrameLayout$LayoutParams;") return "Landroid/view/ViewGroup$MarginLayoutParams;";
        if (type == "Landroid/view/ViewGroup$MarginLayoutParams;") return "Landroid/view/ViewGroup$LayoutParams;";
        if (type == "Landroid/widget/FrameLayout;") return "Landroid/view/ViewGroup;";
        if (type == "Landroid/view/ViewGroup;" || type == "Landroid/widget/TextView;") return "Landroid/view/View;";
        if (type == "Landroid/widget/EditText;") return "Landroid/widget/TextView;";
        if (type == "Landroid/app/AlertDialog;") return "Landroid/app/Dialog;";
        if (type == "Landroid/app/Dialog;") return "Landroid/content/DialogInterface;";
        if (type == "Ljava/lang/Throwable;") return "Ljava/lang/Object;";
        if (type == "Ljava/lang/Exception;" || type == "Ljava/lang/Error;") {
            return "Ljava/lang/Throwable;";
        }
        if (type == "Landroid/content/pm/PackageManager$NameNotFoundException;" ||
            type == "Ljava/util/concurrent/ExecutionException;" || type == "Ljava/lang/InterruptedException;" ||
            type == "Lorg/json/JSONException;") {
            return "Ljava/lang/Exception;";
        }
        if (type == "Ljava/lang/RuntimeException;" ||
            type == "Ljava/lang/ReflectiveOperationException;" ||
            type == "Ljava/io/IOException;" ||
            type == "Ljava/security/GeneralSecurityException;") {
            return "Ljava/lang/Exception;";
        }
        if (type == "Ljava/lang/ClassCastException;" ||
            type == "Ljava/lang/NullPointerException;" ||
            type == "Ljava/lang/IllegalArgumentException;" ||
            type == "Ljava/lang/IllegalStateException;" ||
            type == "Ljava/lang/UnsupportedOperationException;" ||
            type == "Ljava/lang/SecurityException;" ||
            type == "Ljava/lang/IndexOutOfBoundsException;" ||
            type == "Ljava/lang/ArithmeticException;" ||
            type == "Ljava/lang/NegativeArraySizeException;" ||
            type == "Ljava/lang/ArrayStoreException;" ||
            type == "Ljava/util/NoSuchElementException;" ||
            type == "Ljava/lang/IllegalMonitorStateException;" ||
            type == "Ljava/lang/IllegalThreadStateException;" ||
            type == "Ljava/security/ProviderException;" ||
            type == "Ljava/util/concurrent/RejectedExecutionException;") {
            return "Ljava/lang/RuntimeException;";
        }
        if (type == "Ljava/util/concurrent/CancellationException;") return "Ljava/lang/IllegalStateException;";
        if (type == "Ljava/lang/ArrayIndexOutOfBoundsException;" ||
            type == "Ljava/lang/StringIndexOutOfBoundsException;") {
            return "Ljava/lang/IndexOutOfBoundsException;";
        }
        if (type == "Ljava/lang/NumberFormatException;") {
            return "Ljava/lang/IllegalArgumentException;";
        }
        if (type == "Ljava/net/BindException;" || type == "Ljava/net/ConnectException;") return "Ljava/net/SocketException;";
        if (type == "Ljava/net/SocketTimeoutException;") return "Ljava/io/InterruptedIOException;";
        if (type == "Ljava/io/FileNotFoundException;" || type == "Ljava/net/UnknownHostException;" ||
            type == "Ljava/net/SocketException;" || type == "Ljava/io/InterruptedIOException;") {
            return "Ljava/io/IOException;";
        }
        if (type == "Ljava/lang/ClassNotFoundException;" ||
            type == "Ljava/lang/NoSuchMethodException;" ||
            type == "Ljava/lang/NoSuchFieldException;" ||
            type == "Ljava/lang/IllegalAccessException;" || type == "Ljava/lang/InstantiationException;" ||
            type == "Ljava/lang/reflect/InvocationTargetException;") {
            return "Ljava/lang/ReflectiveOperationException;";
        }
        if (type == "Ljava/net/URISyntaxException;") return "Ljava/lang/Exception;";
        if (type == "Ljava/security/NoSuchAlgorithmException;") return "Ljava/security/GeneralSecurityException;";
        if (type == "Ljava/lang/IndexOutOfBoundsException;") return "Ljava/lang/RuntimeException;";
        if (type == "Ljava/io/ByteArrayOutputStream;" || type == "Ljava/io/OutputStream;") {
            return "Ljava/lang/Object;";
        }
        if (type == "Ljava/io/FilterOutputStream;") return "Ljava/io/OutputStream;";
        if (type == "Ljava/util/zip/DeflaterOutputStream;") return "Ljava/io/FilterOutputStream;";
        if (type == "Ljava/util/zip/GZIPOutputStream;") {
            return "Ljava/util/zip/DeflaterOutputStream;";
        }
        if (type == "Ljava/text/Format;") return "Ljava/lang/Object;";
        if (type == "Ljava/text/DateFormat;") return "Ljava/text/Format;";
        if (type == "Ljava/text/SimpleDateFormat;") return "Ljava/text/DateFormat;";
        return nullptr;
    };
    std::string current = from;
    while (const char* parent = builtin_superclass(current)) {
        current = parent;
        if (current == to) return true;
    }
    if ((from == "Ljava/util/Collections$ReverseComparator;" || from == "Ltvbox/runtime/IntKeyComparator;") && to == "Ljava/util/Comparator;") return true;
    if (callSiteClass(from) && to == kCallSite) return true;
    if (from == kByteBuffer && to == "Ljava/nio/Buffer;") return true;
    const bool map_implementation = from == "Ljava/util/HashMap;" ||
        from == "Ljava/util/LinkedHashMap;" || from == "Ljava/util/TreeMap;" ||
        from == "Ljava/util/Hashtable;" || from == "Ljava/util/concurrent/ConcurrentHashMap;";
    if (map_implementation && to == "Ljava/util/Map;") return true;
    if ((from == "Ljava/util/HashMap;" || from == "Ljava/util/LinkedHashMap;" ||
         from == "Ljava/util/TreeMap;" || from == "Ljava/util/concurrent/ConcurrentHashMap;") &&
        to == "Ljava/util/AbstractMap;") return true;
    const bool list_implementation = from == "Ljava/util/ArrayList;" ||
        from == "Ljava/util/LinkedList;" || from == "Ljava/util/Vector;" ||
        from == "Ljava/util/Stack;" || from == "Ljava/util/Arrays$ArrayList;";
    if (list_implementation && (to == "Ljava/util/List;" || to == "Ljava/util/Collection;" ||
                                to == "Ljava/lang/Iterable;")) return true;
    const bool set_implementation = from == "Ljava/util/HashSet;" ||
        from == "Ljava/util/LinkedHashSet;" || from == "Ljava/util/TreeSet;";
    if (set_implementation && (to == "Ljava/util/Set;" || to == "Ljava/util/Collection;" ||
                               to == "Ljava/lang/Iterable;")) return true;
    if (to == "Lcom/google/gson/JsonElement;" &&
        (from == "Lcom/google/gson/JsonArray;" || from == "Lcom/google/gson/JsonObject;" ||
         from == "Lcom/google/gson/JsonPrimitive;" || from == "Lcom/google/gson/JsonNull;")) return true;
    if ((from == "Ljava/lang/reflect/Method;" || from == "Ljava/lang/reflect/Constructor;") &&
        to == "Ljava/lang/reflect/Executable;") return true;
    if ((from == "Ljava/lang/reflect/Method;" || from == "Ljava/lang/reflect/Constructor;" ||
         from == "Ljava/lang/reflect/Field;" || from == "Ljava/lang/reflect/Executable;") &&
        to == "Ljava/lang/reflect/AccessibleObject;") return true;
    if ((from[0] == '[' && (to == "Ljava/lang/Cloneable;" || to == "Ljava/io/Serializable;")) ||
        (from == "Ljava/lang/String;" && (to == "Ljava/lang/CharSequence;" ||
         to == "Ljava/lang/Comparable;" || to == "Ljava/io/Serializable;"))) return true;
    if (from[0] == '[' && !to.empty() && to[0] == '[' && reference(from.substr(1)) && reference(to.substr(1))) {
        return dynamicTypeMatches(from.substr(1), to.substr(1));
    }
    for (const char* primitive : {"Z", "B", "S", "C", "I", "J", "F", "D"}) {
        if (from == boxType(primitive)) {
            return to == "Ljava/lang/Comparable;" || to == "Ljava/io/Serializable;" ||
                   (to == "Ljava/lang/Number;" && primitive[0] != 'Z' && primitive[0] != 'C');
        }
    }
    return false;
}

bool BytecodeInterpreter::canAdaptDynamicType(const std::string& from, const std::string& to) const {
    if (from == to || from == "V" || to == "V") return true;
    if (reference(from)) {
        if (reference(to)) return true;
        for (const char* primitive : {"Z", "B", "S", "C", "I", "J", "F", "D"}) {
            if (widening(primitive, to) && dynamicTypeMatches(boxType(primitive), from)) return true;
        }
        return false;
    }
    return reference(to) ? dynamicTypeMatches(boxType(from), to) : widening(from, to);
}

bool BytecodeInterpreter::adaptDynamicValue(const Value& input, const std::string& from,
                                            const std::string& to, Value& output) {
    if (to == "V") { output = Value(); return true; }
    if (from == "V") {
        output = fieldValue(to, Value());
        return true;
    }
    if (reference(to)) {
        if (!reference(from)) {
            if (!dynamicTypeMatches(boxType(from), to)) return false;
            Value primitive;
            if (!adaptDynamicValue(input, from, from, primitive)) return false;
            auto* boxed = newObject(boxType(from));
            boxed->setField("value", primitive);
            output = Value::makeObject(boxed);
            return true;
        }
        if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
            output = Value::makeObject(nullptr);
            return true;
        }
        const auto component_offset = to.find_first_not_of('[');
        const auto component_type = component_offset == std::string::npos
            ? to : to.substr(component_offset);
        const bool loader_sensitive_target = dex_bundle_.findClass(component_type) != nullptr;
        if ((loader_sensitive_target && !dynamicInstanceOf(input, to)) ||
            (!loader_sensitive_target && from != to && !dynamicTypeMatches(from, to) &&
             !dynamicInstanceOf(input, to))) {
            throwException("Ljava/lang/ClassCastException;", "MethodHandle reference conversion");
            return false;
        }
        output = input;
        return true;
    }
    if (reference(from)) {
        if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
            throwException("Ljava/lang/NullPointerException;", "MethodHandle unboxing null");
            return false;
        }
        const auto* boxed = asJavaObject(input);
        for (const char* primitive : {"Z", "B", "S", "C", "I", "J", "F", "D"}) {
            if (boxed != nullptr && boxed->class_name == boxType(primitive) && widening(primitive, to)) {
                return adaptDynamicValue(boxed->getField("value"), primitive, to, output);
            }
        }
        throwException("Ljava/lang/ClassCastException;", "MethodHandle unboxing conversion");
        return false;
    }
    if (!widening(from, to)) return false;
    const int64_t integer = from == "B" ? static_cast<int8_t>(input.asInt()) :
                            from == "S" ? static_cast<int16_t>(input.asInt()) :
                            from == "C" ? static_cast<uint16_t>(input.asInt()) :
                            from == "F" || from == "D" ? 0 : input.asLong();
    if (to == "Z") output = Value::makeBool(input.asBool());
    else if (to == "J") output = Value::makeLong(integer);
    else if (to == "F") output = Value::makeFloat(from == "F" ? floatValue(input) : static_cast<float>(integer));
    else if (to == "D") output = Value::makeDouble(from == "D" ? doubleValue(input) :
        from == "F" ? static_cast<double>(floatValue(input)) : static_cast<double>(integer));
    else output = Value::makeInt(static_cast<int32_t>(integer));
    return true;
}

Value BytecodeInterpreter::invokeHandle(const Value& input, const MethodPrototype& prototype,
                                        const std::vector<Value>& args, bool exact) {
    const auto* handle = dynamic_cast<const MethodHandleObject*>(asJavaObject(input));
    if (handle == nullptr) {
        throwException(input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)
                       ? "Ljava/lang/NullPointerException;" : kWrongType, "MethodHandle receiver");
        return Value();
    }
    const auto& target_type = handle->prototype;
    if (args.size() != target_type.parameters.size() || args.size() != prototype.parameters.size() ||
        (exact && prototype.descriptor() != target_type.descriptor())) {
        throwException(kWrongType, "MethodHandle expected " + target_type.descriptor() + ", got " + prototype.descriptor());
        return Value();
    }
    if (!canAdaptDynamicType(target_type.return_type, prototype.return_type) ||
        !std::equal(prototype.parameters.begin(), prototype.parameters.end(), target_type.parameters.begin(),
            [this](const auto& from, const auto& to) { return canAdaptDynamicType(from, to); })) {
        throwException(kWrongType, "MethodHandle cannot adapt " + target_type.descriptor() + " to " + prototype.descriptor());
        return Value();
    }
    std::vector<Value> converted;
    for (size_t i = 0; i < args.size(); ++i) {
        Value value;
        if (!adaptDynamicValue(args[i], prototype.parameters[i], target_type.parameters[i], value)) {
            if (!execution().exception_pending) throwException(kWrongType, "Incompatible MethodHandle argument conversion");
            return Value();
        }
        converted.push_back(std::move(value));
    }

    if (execution().handle_depth >= execution().stack.maxDepth()) {
        throwException("Ljava/lang/StackOverflowError;", "MethodHandle invocation depth");
        return Value();
    }
    struct HandleDepth {
        size_t& depth;
        explicit HandleDepth(size_t& depth) : depth(depth) { ++depth; }
        ~HandleDepth() { --depth; }
    } depth(execution().handle_depth);
    const auto kind = handle->handle.kind;
    const auto index = handle->handle.index;
    Value result;
    if (handle->call) {
        result = handle->call(converted);
    } else if (const auto& dex = *handle->dex; kind < MethodHandleKind::Static) {
        auto owner = dex.getFieldClassName(index);
        const auto name = dex.getFieldName(index);
        const auto type = dex.getFieldType(index);
        const bool is_static = kind == MethodHandleKind::StaticGet || kind == MethodHandleKind::StaticPut;
        const auto resolved = dex_bundle_.fieldOwner(owner, name, type, is_static);
        if (is_static) {
            if (!resolved.empty()) owner = resolved;
            auto* field_loader = loaderForClassName(owner, handle->defining_loader);
            if (execution().exception_pending) return Value();
            if (field_loader == nullptr) field_loader = handle->defining_loader;
            ensureClassInitialized(owner, field_loader);
            if (execution().exception_pending || hasError()) return Value();
            if (kind == MethodHandleKind::StaticPut) staticField(owner, name, field_loader) = converted[0];
            else result = fieldValue(type, staticField(owner, name, field_loader));
        } else {
            auto* receiver = asJavaObject(converted[0]);
            if (receiver == nullptr) {
                throwException("Ljava/lang/NullPointerException;", "MethodHandle field receiver");
                return Value();
            }
            const auto key = resolved.empty() ? name : resolved + "->" + name + ':' + type;
            if (kind == MethodHandleKind::InstancePut) receiver->setField(key, converted[1]);
            else result = fieldValue(type, receiver->getField(key));
        }
    } else {
        const auto* method = dex.getMethod(index);
        auto owner = method->class_name;
        if (kind == MethodHandleKind::Constructor) {
            auto* target_loader = loaderForClassName(owner, handle->defining_loader);
            if (execution().exception_pending) return Value();
            if (target_loader == nullptr) target_loader = handle->defining_loader;
            ensureClassInitialized(owner, target_loader);
            if (execution().exception_pending || hasError()) return Value();
            result = Value::makeObject(newObjectForLoader(owner, target_loader));
            converted.insert(converted.begin(), result);
        } else if (kind != MethodHandleKind::Static && classNameOf(converted[0]).empty()) {
            throwException("Ljava/lang/NullPointerException;", "MethodHandle target receiver");
            return Value();
        }
        ResolvedMethod target;
        if (kind == MethodHandleKind::Instance || kind == MethodHandleKind::Interface) {
            target = dex_bundle_.findMethod(classNameOf(converted[0]), method->name, method->descriptor);
        } else if (kind == MethodHandleKind::Static) {
            target = dex_bundle_.findMethod(owner, method->name, method->descriptor);
        } else {
            target = dex_bundle_.declaredMethod(owner, method->name, method->descriptor);
        }
        if (!target && !BuiltinRegistry::instance().isBuiltinClass(owner)) {
            throwException("Ljava/lang/NoSuchMethodError;", owner + "->" + method->name + method->descriptor);
            return Value();
        }
        auto* initiating_loader = kind == MethodHandleKind::Static ? handle->defining_loader
            : asJavaObject(converted.front()) != nullptr
                ? asJavaObject(converted.front())->defining_loader : handle->defining_loader;
        auto* target_loader = loaderForClassName(target ? target.method->class_name : owner,
                                                 initiating_loader);
        if (execution().exception_pending) return Value();
        if (target_loader == nullptr) target_loader = initiating_loader;
        const Value returned = target ? invoke(target, converted, target_loader)
                                      : runFrame(dex, *method, converted, target_loader);
        if (kind != MethodHandleKind::Constructor) result = returned;
    }
    if (execution().exception_pending || hasError()) return Value();
    Value output;
    if (!adaptDynamicValue(result, target_type.return_type, prototype.return_type, output) && !execution().exception_pending) {
        throwException(kWrongType, "Incompatible MethodHandle return conversion");
    }
    return output;
}

Value BytecodeInterpreter::invokePolymorphic(const DecodedInstruction& insn, CallFrame& frame) {
    const DexFile& dex = *frame.dex;
    const auto* method = dex.getMethod(insn.index);
    MethodPrototype prototype;
    std::vector<Value> args;
    if (method == nullptr || (method->class_name != kVarHandle &&
        (method->class_name != kHandle || (method->name != "invoke" && method->name != "invokeExact")))) {
        dynamicError(frame, insn, "Unsupported signature-polymorphic target");
        return Value();
    }
    if (!dex.getPrototype(insn.proto_index, prototype) || !readDynamicArguments(insn, frame, prototype, true, args)) {
        dynamicError(frame, insn, "Invalid polymorphic prototype or register list");
        return Value();
    }
    const Value receiver = args.front();
    args.erase(args.begin());
    if (method->class_name == kVarHandle) return accessVariable(receiver, method->name, prototype, args);
    return invokeHandle(receiver, prototype, args, method->name == "invokeExact");
}

Value BytecodeInterpreter::invokeDynamicBuiltin(const MethodInfo& method,
                                                const std::vector<Value>& args, bool& handled) {
    const auto& owner = method.class_name;
    const auto& name = method.name;
    if (owner != kHandle && owner != kMethodType && owner != kLookup && owner != kHandles &&
        owner != kVarHandle && owner != kCallSite && owner != kByteBuffer &&
        owner != kByteOrder && owner != kSerializedLambda && owner != "Ljava/nio/Buffer;" &&
        !callSiteClass(owner)) return Value();
    handled = true;
    const auto fail = [&](const char* type, const char* message) {
        throwException(type, message);
        return Value();
    };
    constexpr auto invalid = "Ljava/lang/IllegalArgumentException;";
    constexpr auto npe = "Ljava/lang/NullPointerException;";
    const auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value(); };
    const auto make = [&](MethodPrototype type, std::function<Value(const std::vector<Value>&)> fn) {
        auto* object = heap_.create<MethodHandleObject>(std::move(type), std::move(fn));
        object->defining_loader = currentClassLoader();
        return Value::makeObject(object);
    };
    const auto* handle = handleOf(arg(0));
    auto* receiver = asJavaObject(arg(0));
    const auto classAccessible = [&](const std::string& caller, int modes, const std::string& target,
                                    JavaObject* caller_loader, JavaObject* target_loader) {
        const auto* definition = dex_bundle_.findClass(target);
        if ((modes & Package) != 0 && caller_loader == target_loader &&
            packageOf(caller) == packageOf(target)) return true;
        return definition && definition->isPublic() && (modes & (Public | Unconditional)) != 0;
    };

    if (owner == kSerializedLambda && receiver) {
        if (name == "getCapturingClass") {
            return Value::makeString(internalName(classDescriptor(receiver->getField("capturingClass"))));
        }
        if (name == "getCapturedArgCount" || name == "getCapturedArg") {
            const auto* values = dynamic_cast<const JavaArray*>(asJavaObject(receiver->getField("capturedArgs")));
            if (!values) return fail(npe, "SerializedLambda captured arguments");
            if (name == "getCapturedArgCount") return Value::makeInt(static_cast<int32_t>(values->length()));
            const auto position = static_cast<size_t>(arg(1).asInt());
            if (position >= values->length()) {
                return fail("Ljava/lang/ArrayIndexOutOfBoundsException;", "SerializedLambda captured argument index");
            }
            return values->get(position);
        }
        static const std::unordered_map<std::string, const char*> fields = {
            {"getFunctionalInterfaceClass", "functionalInterfaceClass"},
            {"getFunctionalInterfaceMethodName", "functionalInterfaceMethodName"},
            {"getFunctionalInterfaceMethodSignature", "functionalInterfaceMethodSignature"},
            {"getImplClass", "implClass"}, {"getImplMethodKind", "implMethodKind"},
            {"getImplMethodName", "implMethodName"}, {"getImplMethodSignature", "implMethodSignature"},
            {"getInstantiatedMethodType", "instantiatedMethodType"},
        };
        const auto field = fields.find(name);
        if (field != fields.end()) return receiver->getField(field->second);
    }

    if (owner == kByteOrder && name == "nativeOrder") {
        const uint16_t word = 1;
        return byteOrder(*reinterpret_cast<const unsigned char*>(&word) == 1);
    }
    if (owner == kByteBuffer || owner == "Ljava/nio/Buffer;") {
        if (name == "wrap" || name == "allocate" || name == "allocateDirect") {
            BufferBytes bytes;
            if (name != "wrap") {
                const auto size = arg(0).asInt();
                if (size < 0) return fail(invalid, "ByteBuffer capacity");
                if (static_cast<size_t>(size) > kMaxBufferCapacity) {
                    return fail("Ljava/lang/OutOfMemoryError;", "ByteBuffer capacity");
                }
                if (name == "allocateDirect") {
                    bytes.native = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(size));
                } else {
                    bytes.array = newArray(ValueType::BYTE, static_cast<size_t>(size));
                    if (bytes.array) bytes.array->class_name = "[B";
                }
            } else {
                bytes.array = dynamic_cast<JavaArray*>(receiver);
            }
            if (!bytes.array && !bytes.native) return fail(npe, "ByteBuffer backing array");
            auto* buffer = heap_.create<ByteBufferObject>(std::move(bytes));
            if (!buffer) return fail("Ljava/lang/OutOfMemoryError;", "ByteBuffer allocation");
            if (args.size() == 3) {
                const auto start = static_cast<size_t>(arg(1).asInt());
                const auto length = static_cast<size_t>(arg(2).asInt());
                if (start > buffer->capacity || length > buffer->capacity - start) {
                    return fail("Ljava/lang/IndexOutOfBoundsException;", "ByteBuffer wrap range");
                }
                buffer->position = start;
                buffer->limit = start + length;
            }
            return Value::makeObject(buffer);
        }
        auto* buffer = dynamic_cast<ByteBufferObject*>(receiver);
        if (!buffer) return fail(npe, "ByteBuffer receiver");
        if (name == "slice" && (args.size() == 1 || args.size() == 3)) {
            const auto start = args.size() == 1 ? buffer->position : static_cast<size_t>(arg(1).asInt());
            if (start > buffer->limit) return fail("Ljava/lang/IndexOutOfBoundsException;", "ByteBuffer slice start");
            const auto length = args.size() == 1 ? buffer->limit - start : static_cast<size_t>(arg(2).asInt());
            if (length > buffer->limit - start) return fail("Ljava/lang/IndexOutOfBoundsException;", "ByteBuffer slice length");
            auto* slice = heap_.create<ByteBufferObject>(*buffer);
            if (!slice) return fail("Ljava/lang/OutOfMemoryError;", "ByteBuffer slice");
            slice->offset += start;
            slice->capacity = slice->limit = length;
            slice->position = 0;
            slice->little = false;
            return Value::makeObject(slice);
        }
        if (name == "asReadOnlyBuffer" || name == "duplicate") {
            auto* copy = heap_.create<ByteBufferObject>(*buffer);
            if (!copy) return fail("Ljava/lang/OutOfMemoryError;", "ByteBuffer duplicate");
            if (name == "asReadOnlyBuffer") copy->read_only = true;
            copy->little = false;
            return Value::makeObject(copy);
        }
        if (name == "position" || name == "limit") {
            auto& field = name == "position" ? buffer->position : buffer->limit;
            if (args.size() == 1) return Value::makeInt(static_cast<int32_t>(field));
            const auto value = static_cast<size_t>(arg(1).asInt());
            const auto max = name == "position" ? buffer->limit : buffer->capacity;
            if (value > max) return fail(invalid, "ByteBuffer position or limit");
            field = value;
            buffer->position = std::min(buffer->position, buffer->limit);
            return arg(0);
        }
        if (name == "capacity") return Value::makeInt(static_cast<int32_t>(buffer->capacity));
        if (name == "isReadOnly") return Value::makeBool(buffer->read_only);
        if (name == "isDirect") return Value::makeBool(buffer->bytes.native != nullptr);
        if (name == "hasArray") return Value::makeBool(buffer->bytes.array && !buffer->read_only);
        if (name == "array" || name == "arrayOffset") {
            if (buffer->bytes.native) return fail("Ljava/lang/UnsupportedOperationException;", "Direct ByteBuffer array");
            if (buffer->read_only) return fail("Ljava/nio/ReadOnlyBufferException;", "Read-only ByteBuffer array");
            return name == "array" ? Value::makeArray(buffer->bytes.array) : Value::makeInt(static_cast<int32_t>(buffer->offset));
        }
        if (name == "order") {
            if (args.size() == 1) return byteOrder(buffer->little);
            const auto* order = asJavaObject(arg(1));
            buffer->little = order && order->getField("little").asBool();
            return arg(0);
        }
        const auto& desc = method.descriptor;
        const bool readingLong = name == "getLong" && (desc == "()J" || desc == "(I)J");
        const bool writingLong = name == "putLong" &&
            (desc == "(J)Ljava/nio/ByteBuffer;" || desc == "(IJ)Ljava/nio/ByteBuffer;");
        if (readingLong || writingLong) {
            constexpr size_t width = sizeof(int64_t);
            if (writingLong && buffer->read_only) {
                return fail("Ljava/nio/ReadOnlyBufferException;", "Read-only ByteBuffer");
            }
            const bool indexed = desc[1] == 'I';
            const auto index = indexed ? static_cast<size_t>(arg(1).asInt()) : buffer->position;
            if (index > buffer->limit || width > buffer->limit - index) {
                const auto* exception = writingLong ? "Ljava/nio/BufferOverflowException;" :
                    "Ljava/nio/BufferUnderflowException;";
                return fail(indexed ? "Ljava/lang/IndexOutOfBoundsException;" : exception,
                            writingLong ? "ByteBuffer.putLong index" : "ByteBuffer.getLong index");
            }
            if (!indexed) buffer->position += width;
            if (writingLong) {
                writeView(buffer->bytes, buffer->offset + index, width, buffer->little, "J", args.back());
                return arg(0);
            }
            return readView(buffer->bytes, buffer->offset + index, width, buffer->little, "J");
        }
        if ((name == "get" && (desc == "()B" || desc == "(I)B")) ||
            (name == "put" && (desc == "(B)Ljava/nio/ByteBuffer;" || desc == "(IB)Ljava/nio/ByteBuffer;"))) {
            const bool writing = name == "put";
            if (writing && buffer->read_only) return fail("Ljava/nio/ReadOnlyBufferException;", "Read-only ByteBuffer");
            const bool indexed = args.size() == (writing ? 3u : 2u);
            const auto index = indexed ? static_cast<size_t>(arg(1).asInt()) : buffer->position;
            if (index >= buffer->limit) {
                return fail(indexed ? "Ljava/lang/IndexOutOfBoundsException;" : writing
                     ? "Ljava/nio/BufferOverflowException;" : "Ljava/nio/BufferUnderflowException;", "ByteBuffer index");
            }
            if (!indexed) ++buffer->position;
            if (!writing) return Value::makeInt(static_cast<int8_t>(buffer->bytes.get(buffer->offset + index)));
            buffer->bytes.set(buffer->offset + index, static_cast<uint8_t>(args.back().asInt()));
            return arg(0);
        }
    }

    if (owner == kHandles && (name == "lookup" || name == "publicLookup")) {
        auto* lookup = newObject(kLookup);
        const auto* caller = execution().stack.current();
        const bool full = name == "lookup" && caller;
        lookup->defining_loader = full ? caller->defining_loader : nullptr;
        lookup->setField("lookupName", Value::makeString(full ? caller->method->class_name : "Ljava/lang/Object;"));
        lookup->setField("lookupModes", Value::makeInt(full ? kFullLookup : Unconditional));
        return Value::makeObject(lookup);
    }
    if (owner == kHandles && name == "privateLookupIn") {
        const auto target = classDescriptor(arg(0));
        const auto* lookup = asJavaObject(arg(1));
        if (target.empty() || !lookup) return fail(npe, "privateLookupIn class or lookup");
        if (!reference(target) || target.front() == '[') return fail(invalid, "privateLookupIn class");
        const auto caller = lookup->getField("lookupName").asString();
        const auto modes = lookup->getField("lookupModes").asInt();
        if ((modes & (Private | Module)) != (Private | Module) ||
            !dex_bundle_.findClass(caller) || !dex_bundle_.findClass(target)) {
            return fail("Ljava/lang/IllegalAccessException;", "privateLookupIn requires a full DEX lookup");
        }
        auto* result = newObject(kLookup);
        result->defining_loader = loaderForClassObject(asJavaObject(arg(0)));
        result->setField("lookupName", Value::makeString(target));
        result->setField("lookupModes", Value::makeInt(Public | Private | Protected | Package | Module));
        return Value::makeObject(result);
    }
    if (owner == kLookup && receiver) {
        const auto caller = receiver->getField("lookupName").asString();
        const auto modes = receiver->getField("lookupModes").asInt();
        if (name == "lookupClass") return classObject(caller, receiver->defining_loader);
        if (name == "lookupModes") return Value::makeInt(modes);
        if (name == "hasFullPrivilegeAccess") {
            return Value::makeBool((modes & (Private | Module)) == (Private | Module));
        }
        if (name == "accessClass" || name == "findClass") {
            std::string descriptor;
            if (name == "accessClass") {
                descriptor = classDescriptor(arg(1));
                if (descriptor.empty()) return fail(npe, "Lookup.accessClass target");
            } else {
                const auto input = arg(1);
                if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                    return fail(npe, "Lookup.findClass name");
                }
                descriptor = javaStringOf(input);
                if (descriptor.empty() || descriptor.find('/') != std::string::npos) {
                    return fail("Ljava/lang/ClassNotFoundException;", "Lookup.findClass binary name");
                }
                std::replace(descriptor.begin(), descriptor.end(), '.', '/');
                if (descriptor.front() != '[') descriptor = 'L' + descriptor + ';';
            }
            const auto component_offset = descriptor.find_first_not_of('[');
            const auto component = component_offset == std::string::npos ? std::string() : descriptor.substr(component_offset);
            if (component.size() == 1 && std::string_view("ZBCSIJFDV").find(component.front()) != std::string_view::npos &&
                (component != "V" || component_offset == 0)) return classObject(descriptor);
            if (!dex_bundle_.findClass(component)) {
                return fail("Ljava/lang/ClassNotFoundException;", "Class is outside the DEX bundle");
            }
            auto* target_loader = loaderForClassName(component, receiver->defining_loader);
            if (execution().exception_pending) return Value();
            if (target_loader == nullptr) target_loader = receiver->defining_loader;
            if (!classAccessible(caller, modes, component, receiver->defining_loader, target_loader)) {
                return fail("Ljava/lang/IllegalAccessException;", "Lookup class access");
            }
            return classObject(descriptor, target_loader);
        }
        if (name == "in" || name == "dropLookupMode") {
            auto target = caller;
            auto result_modes = modes;
            if (name == "in") {
                target = classDescriptor(arg(1));
                if (target.empty()) return fail(npe, "Lookup.in target");
                if (!reference(target) || target.front() == '[') return fail(invalid, "Lookup.in target");
                auto* target_loader = loaderForClassObject(asJavaObject(arg(1)));
                const auto* target_definition = dex_bundle_.findClass(target);
                if (target_definition && !classAccessible(caller, modes, target,
                                                          receiver->defining_loader, target_loader)) {
                    return fail("Ljava/lang/IllegalAccessException;", "Lookup.in class access");
                }
                if (caller == target && receiver->defining_loader == target_loader) return arg(0);
                result_modes &= ~(Private | Protected | Original);
                if (packageOf(caller) != packageOf(target) ||
                    receiver->defining_loader != target_loader) result_modes &= ~Package;
                const auto* definition = dex_bundle_.findClass(target);
                if (!definition) result_modes &= Public | Unconditional;
                else if (!definition->isPublic() && (result_modes & Package) == 0) result_modes = 0;
            } else {
                switch (arg(1).asInt()) {
                    case Public: result_modes = 0; break;
                    case Private: result_modes &= ~(Private | Protected | Original); break;
                    case Package: result_modes &= ~(Private | Protected | Package | Original); break;
                    case Module: result_modes &= Public | Unconditional; break;
                    case Unconditional: result_modes &= ~(Unconditional | Protected | Original); break;
                    case Protected:
                    case Original: result_modes &= ~(Protected | Original); break;
                    default: return fail(invalid, "Invalid lookup mode");
                }
            }
            auto* result = newObject(kLookup);
            result->defining_loader = name == "in"
                ? loaderForClassObject(asJavaObject(arg(1))) : receiver->defining_loader;
            result->setField("lookupName", Value::makeString(target));
            result->setField("lookupModes", Value::makeInt(result_modes));
            return Value::makeObject(result);
        }
    }
    if (owner == kMethodType && name == "methodType") {
        MethodPrototype prototype{{}, classDescriptor(arg(0))};
        for (size_t i = 1; i < args.size(); ++i) {
            if (const auto* array = dynamic_cast<const JavaArray*>(asJavaObject(args[i]))) {
                for (const auto& value : array->elements) prototype.parameters.push_back(classDescriptor(value));
            } else if (const auto* other = typeOf(args[i])) {
                prototype.parameters.insert(prototype.parameters.end(), other->prototype.parameters.begin(),
                                            other->prototype.parameters.end());
            } else {
                prototype.parameters.push_back(classDescriptor(args[i]));
            }
        }
        if (prototype.return_type.empty()) return fail(npe, "MethodType return type");
        for (const auto& type : prototype.parameters) {
            if (type.empty()) return fail(npe, "MethodType parameter");
            if (type == "V") return fail(invalid, "MethodType void parameter");
        }
        return makeMethodType(std::move(prototype));
    }
    if (owner == kMethodType && name == "toMethodDescriptorString") {
        if (const auto* type = typeOf(arg(0))) return Value::makeString(type->prototype.descriptor());
    }
    const bool getter = name == "findGetter" || name == "findStaticGetter";
    const bool setter = name == "findSetter" || name == "findStaticSetter";
    if (owner == kLookup && (getter || setter || name == "findStatic" || name == "findVirtual" || name == "findSpecial" ||
                             name == "findConstructor" || name == "findVarHandle" ||
                             name == "findStaticVarHandle")) {
        const auto target_class = classDescriptor(arg(1));
        auto* target_class_loader = loaderForClassObject(asJavaObject(arg(1)));
        const bool constructor = name == "findConstructor";
        const auto member = constructor ? "<init>" : javaStringOf(arg(2));
        const auto caller = receiver ? receiver->getField("lookupName").asString() : "";
        const auto modes = receiver ? receiver->getField("lookupModes").asInt() : 0;
        if (target_class.empty()) return fail(npe, "Lookup class");
        const auto accessible = [&](uint32_t flags, const std::string& declaring) {
            const auto* definition = dex_bundle_.findClass(declaring);
            auto* declaring_loader = loaderForClassName(declaring, target_class_loader);
            if (declaring_loader == nullptr) declaring_loader = target_class_loader;
            const bool same_package = (modes & Package) != 0 &&
                receiver->defining_loader == declaring_loader && packageOf(caller) == packageOf(declaring);
            if ((flags & ACC_PRIVATE) != 0) return declaring == caller &&
                declaring_loader == receiver->defining_loader && (modes & Private) != 0;
            if (same_package || ((flags & ACC_PUBLIC) != 0 && (modes & (Public | Unconditional)) != 0 &&
                                 definition && definition->isPublic())) return true;
            JavaObject caller_type(caller);
            caller_type.defining_loader = receiver->defining_loader;
            return (modes & Protected) != 0 && (flags & ACC_PROTECTED) != 0 &&
                   dynamicInstanceOf(Value::makeObject(&caller_type), declaring, declaring_loader);
        };
        const auto receiverType = [&](uint32_t flags, const std::string& declaring) {
            auto* declaring_loader = loaderForClassName(declaring, target_class_loader);
            auto* requested_loader = loaderForClassName(target_class, target_class_loader);
            if (execution().exception_pending) return target_class;
            if (declaring_loader == nullptr) declaring_loader = target_class_loader;
            if (requested_loader == nullptr) requested_loader = target_class_loader;
            JavaObject caller_type(caller);
            caller_type.defining_loader = receiver->defining_loader;
            if ((flags & ACC_PROTECTED) != 0 &&
                (packageOf(caller) != packageOf(declaring) || receiver->defining_loader != declaring_loader) &&
                dynamicInstanceOf(Value::makeObject(&caller_type), declaring, declaring_loader) &&
                dynamicInstanceOf(Value::makeObject(&caller_type), target_class, requested_loader)) {
                return caller;
            }
            return target_class;
        };
        const auto* requested = dex_bundle_.findClass(target_class);
        auto* requested_loader = loaderForClassName(target_class, target_class_loader);
        if (execution().exception_pending) return Value();
        if (requested_loader == nullptr) requested_loader = target_class_loader;
        if (requested && !classAccessible(caller, modes, target_class,
                                          receiver->defining_loader, requested_loader)) {
            return fail("Ljava/lang/IllegalAccessException;", "Lookup class access");
        }
        if (getter || setter || name == "findVarHandle" || name == "findStaticVarHandle") {
            const auto field_type = classDescriptor(arg(3));
            if (field_type.empty()) return fail(npe, "Lookup field type");
            const bool is_static = name == "findStaticVarHandle" || name == "findStaticGetter" || name == "findStaticSetter";
            const auto declaring = dex_bundle_.fieldOwner(target_class, member, field_type, is_static);
            const auto* definition = dex_bundle_.findClass(declaring);
            if (!definition) {
                if (!dex_bundle_.fieldOwner(target_class, member, field_type, !is_static).empty()) {
                    return fail("Ljava/lang/IllegalAccessException;", "Lookup field staticness mismatch");
                }
                return fail("Ljava/lang/NoSuchFieldException;", "Lookup field missing");
            }
            const auto& fields = is_static ? definition->static_fields : definition->instance_fields;
            const auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& f) {
                return f.name == member && f.type == field_type;
            });
            if (field == fields.end()) return fail("Ljava/lang/NoSuchFieldException;", "VarHandle field lookup");
            const bool field_accessible = accessible(field->access_flags, declaring);
            if (execution().exception_pending) return Value();
            if (!field_accessible || (setter && field->isFinal())) {
                TVBOX_LOGD("lookup",
                    "Lookup field rejected: caller=%s declaring=%s field=%s modes=0x%x flags=0x%x caller_loader=%p target_loader=%p",
                    caller.c_str(), declaring.c_str(), member.c_str(), static_cast<unsigned>(modes),
                    field->access_flags, static_cast<void*>(receiver->defining_loader),
                    static_cast<void*>(target_class_loader));
                return fail("Ljava/lang/IllegalAccessException;", "Lookup field access");
            }
            const auto coordinate = receiverType(field->access_flags, declaring);
            if (execution().exception_pending) return Value();
            if (getter || setter) {
                const auto kind = is_static ? (getter ? MethodHandleKind::StaticGet : MethodHandleKind::StaticPut)
                                            : (getter ? MethodHandleKind::InstanceGet : MethodHandleKind::InstancePut);
                const auto result = makeMethodHandle(*dex_bundle_.findDex(declaring), DexMethodHandle{kind, field->field_idx});
                auto* field_loader = loaderForClassName(declaring, target_class_loader);
                if (execution().exception_pending) return Value();
                static_cast<MethodHandleObject*>(asJavaObject(result))->defining_loader =
                    field_loader != nullptr ? field_loader : target_class_loader;
                if (!is_static) static_cast<MethodHandleObject*>(asJavaObject(result))->prototype.parameters[0] = coordinate;
                return result;
            }
            auto* variable = heap_.create<VarHandleObject>(is_static ? declaring : coordinate,
                declaring + "->" + member, field_type, is_static, field->isFinal());
            variable->defining_loader = loaderForClassName(declaring, target_class_loader);
            if (execution().exception_pending) return Value();
            if (variable->defining_loader == nullptr) variable->defining_loader = target_class_loader;
            return Value::makeObject(variable);
        }
        const auto* type = typeOf(arg(constructor ? 2 : 3));
        if (!type) return fail(npe, "Lookup method type");
        const auto descriptor = type->prototype.descriptor();
        auto target = constructor ? dex_bundle_.declaredMethod(target_class, member, descriptor)
                                  : dex_bundle_.findMethod(target_class, member, descriptor);
        if (!target) return fail("Ljava/lang/NoSuchMethodException;", "MethodHandle method lookup");
        const bool method_accessible = accessible(target.method->access_flags, target.method->class_name);
        if (execution().exception_pending) return Value();
        if (target.method->is_static != (name == "findStatic") || !method_accessible) {
            return fail("Ljava/lang/IllegalAccessException;", "MethodHandle method access");
        }
        const bool special = name == "findSpecial";
        if (special) {
            const auto special_caller = classDescriptor(arg(4));
            if (special_caller.empty()) return fail(npe, "findSpecial caller");
            auto* special_loader = loaderForClassObject(asJavaObject(arg(4)));
            JavaObject caller_type(caller);
            caller_type.defining_loader = receiver->defining_loader;
            const bool caller_matches = dynamicInstanceOf(Value::makeObject(&caller_type),
                                                          target_class, target_class_loader);
            if (execution().exception_pending) return Value();
            if (special_caller != caller || special_loader != receiver->defining_loader ||
                (modes & Private) == 0 || member == "<init>" || !caller_matches) {
                return fail("Ljava/lang/IllegalAccessException;", "findSpecial caller access");
            }
            const auto* lookup_class = dex_bundle_.findClass(caller);
            if (caller != target_class && requested && !requested->isInterface() && lookup_class &&
                !lookup_class->super_name.empty()) {
                if (const auto parent = dex_bundle_.findMethod(lookup_class->super_name, member, descriptor);
                    parent && !parent.method->is_static && !parent.method->isPrivate()) {
                    target = parent;
                }
            }
        }
        const auto* definition = dex_bundle_.findClass(target.method->class_name);
        const auto kind = constructor ? MethodHandleKind::Constructor
            : target.method->is_static ? MethodHandleKind::Static
            : (special || target.method->isPrivate()) ? MethodHandleKind::Direct
            : definition && definition->isInterface() ? MethodHandleKind::Interface : MethodHandleKind::Instance;
        const auto result = makeMethodHandle(*target.dex, DexMethodHandle{kind, target.method->method_idx});
        auto* target_loader = loaderForClassName(target.method->class_name, target_class_loader);
        if (execution().exception_pending) return Value();
        static_cast<MethodHandleObject*>(asJavaObject(result))->defining_loader =
            target_loader != nullptr ? target_loader : target_class_loader;
        if (!constructor && !target.method->is_static) {
            const auto coordinate = special ? caller
                : receiverType(target.method->access_flags, target.method->class_name);
            if (execution().exception_pending) return Value();
            static_cast<MethodHandleObject*>(asJavaObject(result))->prototype.parameters[0] =
                coordinate;
        }
        return result;
    }

    if (owner == kHandle && handle && name == "type") return makeMethodType(handle->prototype);
    if (owner == kHandle && handle && name == "asType") {
        const auto* type = typeOf(arg(1));
        if (!type) return fail(npe, "asType method type");
        const auto& adapted = type->prototype;
        const auto& target = handle->prototype;
        if (adapted.parameters.size() != target.parameters.size() ||
            !canAdaptDynamicType(target.return_type, adapted.return_type) ||
            !std::equal(adapted.parameters.begin(), adapted.parameters.end(), target.parameters.begin(),
                [this](const auto& from, const auto& to) { return canAdaptDynamicType(from, to); })) {
            return fail(kWrongType, "asType incompatible prototype");
        }
        return make(adapted, [this, original = arg(0), adapted](const auto& values) {
            return invokeHandle(original, adapted, values, false);
        });
    }
    if ((owner == kHandle && name == "bindTo") || (owner == kHandles && name == "insertArguments")) {
        if (!handle) return fail(npe, "bound MethodHandle");
        const bool bind = name == "bindTo";
        const auto& original = handle->prototype;
        const int position = bind ? 0 : arg(1).asInt();
        const auto* array = bind ? nullptr : dynamic_cast<const JavaArray*>(asJavaObject(arg(2)));
        if (!bind && !array) return fail(npe, "insertArguments values");
        auto inserted = bind ? std::vector<Value>{arg(1)} : array->elements;
        if (position < 0 || static_cast<size_t>(position) > original.parameters.size() ||
            inserted.size() > original.parameters.size() - position ||
            (bind && !reference(original.parameters[0]))) return fail(invalid, "Invalid bound argument position or type");
        for (size_t i = 0; i < inserted.size(); ++i) {
            // The existing numeric valueOf builtins store most boxed numbers inline.
            auto from = primitiveTypeOf(inserted[i]);
            if (from.empty()) from = "Ljava/lang/Object;";
            Value converted;
            if (!adaptDynamicValue(inserted[i], from, original.parameters[position + i], converted)) {
                if (execution().exception_pending) return Value();
                return fail(kWrongType, "Invalid bound argument");
            }
            inserted[i] = std::move(converted);
        }
        auto bound = original;
        bound.parameters.erase(bound.parameters.begin() + position,
                               bound.parameters.begin() + position + inserted.size());
        return make(std::move(bound), [this, target = arg(0), original, position, inserted](const auto& args) {
            auto values = args;
            values.insert(values.begin() + position, inserted.begin(), inserted.end());
            return invokeHandle(target, original, values, true);
        });
    }
    if (owner == kHandles && name == "filterReturnValue") {
        const auto* filter = handleOf(arg(1));
        if (!handle || !filter) return fail(npe, "filterReturnValue handle");
        auto result_type = handle->prototype;
        const auto& filter_type = filter->prototype;
        const bool is_void = result_type.return_type == "V";
        if (filter_type.parameters.size() != (is_void ? 0u : 1u) ||
            (!is_void && filter_type.parameters[0] != result_type.return_type)) {
            return fail(invalid, "filterReturnValue incompatible types");
        }
        result_type.return_type = filter_type.return_type;
        return make(std::move(result_type), [this, target = arg(0), post = arg(1), handle, filter, is_void](const auto& values) {
            const auto value = invokeHandle(target, handle->prototype, values, true);
            if (execution().exception_pending || hasError()) return Value();
            return invokeHandle(post, filter->prototype, is_void ? std::vector<Value>{} : std::vector<Value>{value}, true);
        });
    }

    if (owner == kHandles && name == "permuteArguments") {
        const auto* type = typeOf(arg(1));
        const auto* indexes = dynamic_cast<const JavaArray*>(asJavaObject(arg(2)));
        if (!handle || !type || !indexes) return fail(npe, "permuteArguments inputs");
        const auto& original = handle->prototype;
        const auto& result = type->prototype;
        if (indexes->length() != original.parameters.size() || original.return_type != result.return_type) {
            return fail(invalid, "permuteArguments incompatible types");
        }
        std::vector<size_t> order;
        for (const auto& index : indexes->elements) {
            const auto position = static_cast<size_t>(index.asInt());
            if (position >= result.parameters.size() || result.parameters[position] != original.parameters[order.size()]) {
                return fail(invalid, "permuteArguments invalid permutation");
            }
            order.push_back(position);
        }
        return make(result, [this, target = arg(0), handle, order = std::move(order)](const auto& args) {
            std::vector<Value> values;
            values.reserve(order.size());
            for (auto position : order) values.push_back(args[position]);
            return invokeHandle(target, handle->prototype, values, true);
        });
    }
    if (owner == kHandles && name == "dropArguments") {
        if (!handle) return fail(npe, "dropArguments target");
        const auto* object = asJavaObject(arg(2));
        const auto* array = dynamic_cast<const JavaArray*>(object);
        const auto* list = dynamic_cast<const JavaList*>(object);
        if (!array && !list) return fail(npe, "dropArguments types");
        const auto& classes = array ? array->elements : list->items;
        auto result = handle->prototype;
        const auto position = static_cast<size_t>(arg(1).asInt());
        if (position > result.parameters.size()) return fail(invalid, "dropArguments position");
        std::vector<std::string> dropped;
        for (const auto& cls : classes) {
            auto type = classDescriptor(cls);
            if (type.empty()) return fail(npe, "dropArguments class");
            if (type == "V") return fail(invalid, "dropArguments void parameter");
            dropped.push_back(std::move(type));
        }
        result.parameters.insert(result.parameters.begin() + position, dropped.begin(), dropped.end());
        return make(std::move(result), [this, target = arg(0), handle, position, count = dropped.size()](const auto& args) {
            auto values = args;
            values.erase(values.begin() + position, values.begin() + position + count);
            return invokeHandle(target, handle->prototype, values, true);
        });
    }
    if (owner == kHandles && name == "filterArguments") {
        const auto* filters = dynamic_cast<const JavaArray*>(asJavaObject(arg(2)));
        if (!handle || !filters) return fail(npe, "filterArguments inputs");
        const auto position = static_cast<size_t>(arg(1).asInt());
        auto result = handle->prototype;
        if (position > result.parameters.size() || filters->length() > result.parameters.size() - position) {
            return fail(invalid, "filterArguments range");
        }
        for (size_t i = 0; i < filters->length(); ++i) {
            const auto& value = filters->elements[i];
            if (value.isNull() || value.type == ValueType::VOID || (value.type == ValueType::INT && !value.asInt())) continue;
            const auto* filter = handleOf(value);
            if (!filter || filter->prototype.parameters.size() != 1 ||
                filter->prototype.return_type != result.parameters[position + i]) {
                return fail(invalid, "filterArguments incompatible filter");
            }
            result.parameters[position + i] = filter->prototype.parameters[0];
        }
        return make(std::move(result), [this, target = arg(0), handle, position, filters = filters->elements](const auto& args) {
            auto values = args;
            for (size_t i = 0; i < filters.size(); ++i) {
                if (const auto* filter = handleOf(filters[i])) {
                    values[position + i] = invokeHandle(filters[i], filter->prototype, {values[position + i]}, true);
                    if (execution().exception_pending || hasError()) return Value();
                }
            }
            return invokeHandle(target, handle->prototype, values, true);
        });
    }
    if (owner == kHandles && name == "guardWithTest") {
        const auto* target = handleOf(arg(1));
        const auto* fallback = handleOf(arg(2));
        if (!handle || !target || !fallback) return fail(npe, "guardWithTest handles");
        if (handle->prototype.return_type != "Z" ||
            target->prototype.descriptor() != fallback->prototype.descriptor() ||
            handle->prototype.parameters.size() > target->prototype.parameters.size() ||
            !std::equal(handle->prototype.parameters.begin(), handle->prototype.parameters.end(),
                        target->prototype.parameters.begin())) return fail(invalid, "guardWithTest incompatible types");
        return make(target->prototype, [this, test = arg(0), yes = arg(1), no = arg(2), handle, target](const auto& args) {
            const auto count = handle->prototype.parameters.size();
            const auto result = invokeHandle(test, handle->prototype, {args.begin(), args.begin() + count}, true);
            if (execution().exception_pending || hasError()) return Value();
            return invokeHandle(result.asBool() ? yes : no, target->prototype, args, true);
        });
    }

    if (owner == kHandles && (name == "byteArrayViewVarHandle" || name == "byteBufferViewVarHandle")) {
        const auto type = classDescriptor(arg(0));
        const auto* order = asJavaObject(arg(1));
        if (type.empty() || !order) return fail(npe, "VarHandle view type or byte order");
        if (type.front() != '[') return fail(invalid, "VarHandle view requires an array class");
        if (type.size() != 2 || std::string_view("SCIJFD").find(type[1]) == std::string_view::npos) {
            return fail("Ljava/lang/UnsupportedOperationException;", "VarHandle view component type");
        }
        auto* view = heap_.create<VarHandleObject>(name == "byteArrayViewVarHandle" ? "[B" : kByteBuffer,
                                                  "", type.substr(1), false, false);
        view->defining_loader = loaderForClassObject(asJavaObject(arg(0)));
        view->view = order->getField("little").asBool()
            ? VarHandleObject::View::LittleEndian : VarHandleObject::View::BigEndian;
        return Value::makeObject(view);
    }
    if (owner == kHandles && name == "arrayElementVarHandle") {
        auto array = classDescriptor(arg(0));
        if (array.empty()) return fail(npe, "VarHandle array class");
        if (array.front() != '[') return fail(invalid, "VarHandle expected an array class");
        auto* variable = heap_.create<VarHandleObject>(array, "", array.substr(1), false, false);
        variable->defining_loader = loaderForClassObject(asJavaObject(arg(0)));
        return Value::makeObject(variable);
    }
    if (owner == kVarHandle) {
        if (name == "fullFence" || name == "acquireFence" || name == "releaseFence" ||
            name == "loadLoadFence" || name == "storeStoreFence") {
            const auto order = name == "fullFence" ? std::memory_order_seq_cst
                : name == "acquireFence" || name == "loadLoadFence" ? std::memory_order_acquire
                : std::memory_order_release;
            std::atomic_thread_fence(order);
            return Value();
        }
        auto* variable = dynamic_cast<VarHandleObject*>(receiver);
        if (!variable) return fail(npe, "VarHandle receiver");
        if (name == "hasInvokeExactBehavior") return Value::makeBool(variable->exact);
        if (name == "withInvokeExactBehavior" || name == "withInvokeBehavior") {
            const bool exact = name == "withInvokeExactBehavior";
            if (variable->exact == exact) return arg(0);
            auto* copy = heap_.create<VarHandleObject>(*variable);
            copy->exact = exact;
            return Value::makeObject(copy);
        }
    }

    if (owner == kMutableCallSite && name == "syncAll") {
        const auto* sites = dynamic_cast<const JavaArray*>(receiver);
        if (!sites) return fail(npe, "MutableCallSite.syncAll array");
        for (const auto& site : sites->elements) {
            if (!asJavaObject(site)) return fail(npe, "MutableCallSite.syncAll element");
        }
        return Value();
    }
    if (receiver && callSiteClass(receiver->class_name)) {
        const Value current = receiver->getField("target");
        const auto* current_handle = handleOf(current);
        if (name == "<init>") {
            Value target = arg(1);
            if (!handleOf(target)) {
                const auto* type = typeOf(target);
                if (!type) return fail(npe, "CallSite target or type");
                target = make(type->prototype, [this](const auto&) {
                    throwException("Ljava/lang/IllegalStateException;", "uninitialized call site");
                    return Value();
                });
            }
            receiver->setField("target", target);
            return Value();
        }
        if (!current_handle) return fail(npe, "CallSite target");
        if (name == "getTarget") return current;
        if (name == "type") return makeMethodType(current_handle->prototype);
        if (name == "setTarget") {
            if (receiver->class_name == kConstantCallSite) return fail("Ljava/lang/UnsupportedOperationException;", "ConstantCallSite target");
            const auto* replacement = handleOf(arg(1));
            if (!replacement) return fail(npe, "CallSite replacement target");
            if (replacement->prototype.descriptor() != current_handle->prototype.descriptor()) {
                return fail(kWrongType, "CallSite target type mismatch");
            }
            receiver->setField("target", arg(1));
            return Value();
        }
        if (name == "dynamicInvoker") {
            if (receiver->class_name == kConstantCallSite) return current;
            const auto prototype = current_handle->prototype;
            return make(prototype, [this, receiver, prototype](const auto& values) {
                return invokeHandle(receiver->getField("target"), prototype, values, true);
            });
        }
    }
    const auto signature = owner + "->" + name + method.descriptor;
    throwException("Ljava/lang/UnsupportedOperationException;", signature);
    return Value();
}

Value BytecodeInterpreter::accessVariable(const Value& input, const std::string& mode,
                                          const MethodPrototype& prototype, const std::vector<Value>& args) {
    const auto fail = [&](const char* type, const char* message) {
        throwException(type, message);
        return Value();
    };
    constexpr auto npe = "Ljava/lang/NullPointerException;";
    constexpr auto unsupported = "Ljava/lang/UnsupportedOperationException;";
    const auto* var = dynamic_cast<const VarHandleObject*>(asJavaObject(input));
    if (!var) return fail(npe, "VarHandle receiver");
    enum class Operation { Read, Write, Compare, Exchange, Swap, Add, Or, And, Xor };
    static const std::unordered_map<std::string, Operation> operations = {
        {"get", Operation::Read}, {"getOpaque", Operation::Read}, {"getAcquire", Operation::Read},
        {"getVolatile", Operation::Read}, {"set", Operation::Write}, {"setOpaque", Operation::Write},
        {"setRelease", Operation::Write}, {"setVolatile", Operation::Write},
        {"compareAndSet", Operation::Compare}, {"weakCompareAndSet", Operation::Compare},
        {"weakCompareAndSetPlain", Operation::Compare}, {"weakCompareAndSetAcquire", Operation::Compare},
        {"weakCompareAndSetRelease", Operation::Compare}, {"compareAndExchange", Operation::Exchange},
        {"compareAndExchangeAcquire", Operation::Exchange}, {"compareAndExchangeRelease", Operation::Exchange},
        {"getAndSet", Operation::Swap}, {"getAndSetAcquire", Operation::Swap}, {"getAndSetRelease", Operation::Swap},
        {"getAndAdd", Operation::Add}, {"getAndAddAcquire", Operation::Add}, {"getAndAddRelease", Operation::Add},
        {"getAndBitwiseOr", Operation::Or}, {"getAndBitwiseOrAcquire", Operation::Or}, {"getAndBitwiseOrRelease", Operation::Or},
        {"getAndBitwiseAnd", Operation::And}, {"getAndBitwiseAndAcquire", Operation::And}, {"getAndBitwiseAndRelease", Operation::And},
        {"getAndBitwiseXor", Operation::Xor}, {"getAndBitwiseXorAcquire", Operation::Xor}, {"getAndBitwiseXorRelease", Operation::Xor},
    };
    const auto it = operations.find(mode);
    if (it == operations.end()) return fail(unsupported, "Unknown VarHandle access mode");
    const auto op = it->second;
    const bool read = op == Operation::Read;
    const bool test = op == Operation::Compare || op == Operation::Exchange;
    const bool array = var->name.empty();
    const auto& type = var->type;
    const bool view = var->view != VarHandleObject::View::None;
    const bool little = var->view == VarHandleObject::View::LittleEndian;
    const size_t width = type == "J" || type == "D" ? 8 : type == "I" || type == "F" ? 4 : 2;
    const auto separator = var->name.find("->");
    if ((!read && var->read_only) ||
        (op == Operation::Add && (reference(type) || type == "Z")) ||
        (op >= Operation::Or && (reference(type) || type == "F" || type == "D")) ||
        (view && width == 2 && op != Operation::Read && op != Operation::Write) ||
        (view && op == Operation::Add && (type == "F" || type == "D"))) {
        return fail(unsupported, "VarHandle access mode unsupported for variable");
    }
    MethodPrototype expected{{}, op == Operation::Write ? "V" : op == Operation::Compare ? "Z" : type};
    if (!var->is_static) expected.parameters.push_back(var->owner);
    if (array) expected.parameters.emplace_back("I");
    const size_t coordinate_count = expected.parameters.size();
    if (!read) expected.parameters.push_back(type);
    if (test) expected.parameters.push_back(type);
    if (args.size() != expected.parameters.size() || args.size() != prototype.parameters.size() ||
        (var->exact && expected.descriptor() != prototype.descriptor()) ||
        !canAdaptDynamicType(expected.return_type, prototype.return_type) ||
        !std::equal(prototype.parameters.begin(), prototype.parameters.end(), expected.parameters.begin(),
            [this](const auto& from, const auto& to) { return canAdaptDynamicType(from, to); })) {
        return fail(kWrongType, "VarHandle access type mismatch");
    }
    std::vector<Value> converted(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        if (!adaptDynamicValue(args[i], prototype.parameters[i], expected.parameters[i], converted[i])) {
            if (execution().exception_pending) return Value();
            return fail(kWrongType, "VarHandle argument conversion");
        }
    }

    Value* slot = nullptr;
    JavaArray* coordinates = nullptr;
    size_t coordinate_index = 0;
    BufferBytes view_bytes;
    size_t view_offset = 0;
    JavaObject* object = nullptr;
    std::string field;
    if (var->is_static) {
        auto* field_loader = loaderForClassName(var->owner, var->defining_loader);
        if (execution().exception_pending) return Value();
        if (field_loader == nullptr) field_loader = var->defining_loader;
        ensureClassInitialized(var->owner, field_loader);
        if (execution().exception_pending || hasError()) return Value();
        slot = &staticField(var->owner, var->name.substr(separator + 2), field_loader);
    } else if (view) {
        const auto index = static_cast<size_t>(converted[1].asInt());
        size_t limit;
        if (var->owner == kByteBuffer) {
            const auto* buffer = dynamic_cast<const ByteBufferObject*>(asJavaObject(converted[0]));
            if (!buffer) return fail(npe, "VarHandle ByteBuffer receiver");
            if (!read && buffer->read_only) {
                return fail("Ljava/nio/ReadOnlyBufferException;", "VarHandle read-only ByteBuffer");
            }
            view_bytes = buffer->bytes;
            view_offset = buffer->offset;
            limit = buffer->limit;
        } else {
            view_bytes.array = dynamic_cast<JavaArray*>(asJavaObject(converted[0]));
            if (!view_bytes.array) return fail(npe, "VarHandle byte array receiver");
            limit = view_bytes.size();
        }
        if (index > limit || width > limit - index) {
            return fail("Ljava/lang/IndexOutOfBoundsException;", "VarHandle view index");
        }
        view_offset += index;
        if (mode != "get" && mode != "set" && view_offset % width != 0) {
            return fail("Ljava/lang/IllegalStateException;", "Unaligned VarHandle view access");
        }
    } else if (array) {
        auto* values = dynamic_cast<JavaArray*>(asJavaObject(converted[0]));
        if (!values) return fail(npe, "VarHandle array receiver");
        const auto index = static_cast<size_t>(converted[1].asInt());
        if (index >= values->length()) return fail("Ljava/lang/ArrayIndexOutOfBoundsException;", "VarHandle index");
        coordinates = values;
        coordinate_index = index;
        if (!read && reference(type) && !dynamicTypeMatches(classNameOf(converted.back()), values->class_name.substr(1)) &&
            !converted.back().isNull()) {
            return fail("Ljava/lang/ArrayStoreException;", "VarHandle array element type");
        }
    } else {
        object = asJavaObject(converted[0]);
        if (!object) return fail(npe, "VarHandle field receiver");
        field = var->name + ':' + type;
    }
    const Value previous = view ? readView(view_bytes, view_offset, width, little, type)
        : fieldValue(type, coordinates ? coordinates->get(coordinate_index) : slot ? *slot : object->getField(field));
    Value result = previous;
    if (!read) {
        const auto& candidate = converted[coordinate_count];
        bool matches = true;
        if (test) {
            if (reference(type)) {
                matches = previous.type == ValueType::STRING && candidate.type == ValueType::STRING
                    ? previous.stringValue() == candidate.stringValue()
                    : previous.asObject() == candidate.asObject() && previous.type != ValueType::STRING &&
                      candidate.type != ValueType::STRING;
            } else if (type == "F") {
                const auto a = floatValue(previous);
                const auto b = floatValue(candidate);
                matches = std::memcmp(&a, &b, sizeof(a)) == 0;
            } else if (type == "D") {
                const auto a = doubleValue(previous);
                const auto b = doubleValue(candidate);
                matches = std::memcmp(&a, &b, sizeof(a)) == 0;
            } else {
                matches = previous.asLong() == candidate.asLong();
            }
        }
        Value next = converted.back();
        if (op == Operation::Add && type == "F") next = Value::makeFloat(floatValue(previous) + floatValue(next));
        else if (op == Operation::Add && type == "D") next = Value::makeDouble(doubleValue(previous) + doubleValue(next));
        else if (op >= Operation::Add) {
            const auto a = static_cast<uint64_t>(previous.asLong());
            const auto b = static_cast<uint64_t>(next.asLong());
            uint64_t bits = a + b;
            if (op == Operation::Or) bits = a | b;
            if (op == Operation::And) bits = a & b;
            if (op == Operation::Xor) bits = a ^ b;
            if (type == "J") next = Value::makeLong(static_cast<int64_t>(bits));
            else if (type == "B") next = Value::makeInt(static_cast<int8_t>(bits));
            else if (type == "S") next = Value::makeInt(static_cast<int16_t>(bits));
            else if (type == "C") next = Value::makeInt(static_cast<uint16_t>(bits));
            else if (type == "Z") next = Value::makeBool(bits != 0);
            else next = Value::makeInt(static_cast<int32_t>(bits));
        }
        if (matches) {
            if (view) writeView(view_bytes, view_offset, width, little, type, next);
            else if (coordinates) coordinates->set(coordinate_index, next);
            else if (slot) *slot = std::move(next);
            else object->setField(field, next);
        }
        if (op == Operation::Compare) result = Value::makeBool(matches);
    }
    Value output;
    if (!adaptDynamicValue(result, expected.return_type, prototype.return_type, output) && !execution().exception_pending) {
        return fail(kWrongType, "VarHandle return conversion");
    }
    return output;
}

Value BytecodeInterpreter::invokeLambda(const MethodInfo& method, const std::vector<Value>& args, bool& handled) {
    if (args.empty()) return Value();
    const auto* candidate = asJavaObject(args.front());
    if (candidate == nullptr || !candidate->lambda_object) return Value();
    const auto* lambda = dynamic_cast<const LambdaObject*>(candidate);
    if (lambda == nullptr || lambda->name != method.name ||
        !dynamicInstanceOf(args.front(), method.class_name)) return Value();
    const MethodPrototype* signature = &lambda->erased;
    if (signature->descriptor() != method.descriptor) {
        const auto bridge = std::find_if(lambda->bridges.begin(), lambda->bridges.end(),
            [&](const auto& entry) { return entry.descriptor() == method.descriptor; });
        if (bridge == lambda->bridges.end()) return Value();
        signature = &*bridge;
    }
    handled = true;
    MethodPrototype type{lambda->capture_types, lambda->instantiated.return_type};
    type.parameters.insert(type.parameters.end(), lambda->instantiated.parameters.begin(), lambda->instantiated.parameters.end());
    auto values = lambda->captured;
    for (size_t i = 1; i < args.size(); ++i) {
        if (i > lambda->instantiated.parameters.size()) {
            throwException(kWrongType, "Lambda argument count");
            return Value();
        }
        Value converted;
        if (!adaptDynamicValue(args[i], signature->parameters[i - 1], lambda->instantiated.parameters[i - 1], converted)) {
            if (!execution().exception_pending) throwException(kWrongType, "Lambda argument conversion");
            return Value();
        }
        values.push_back(std::move(converted));
    }
    const Value result = invokeHandle(lambda->target, type, values, false);
    if (execution().exception_pending || hasError()) return Value();
    Value output;
    if (!adaptDynamicValue(result, type.return_type, signature->return_type, output) && !execution().exception_pending) {
        throwException(kWrongType, "Lambda return conversion");
    }
    return output;
}

Value BytecodeInterpreter::invokeCustom(const DecodedInstruction& insn, CallFrame& frame) {
    const DexFile& dex = *frame.dex;
    DexCallSite site;
    DexMethodHandle bootstrap{};
    std::vector<Value> args;
    if (!dex.getCallSite(insn.index, site) || !dex.getMethodHandle(site.bootstrap_index, bootstrap) ||
        bootstrap.kind != MethodHandleKind::Static || !readDynamicArguments(insn, frame, site.prototype, false, args)) {
        dynamicError(frame, insn, "Invalid call site, bootstrap, or register list");
        return Value();
    }
    const auto* method = dex.getMethod(bootstrap.index);
    if (method == nullptr) {
        dynamicError(frame, insn, "Invalid bootstrap method");
        return Value();
    }

    if (method->class_name == "Ljava/lang/invoke/StringConcatFactory;" &&
        (method->name == "makeConcat" || method->name == "makeConcatWithConstants")) {
        if (method->name == "makeConcatWithConstants" &&
            (site.constants.empty() || site.constants.front().kind != DexConstantKind::String)) {
            throwException(kBootstrapError, "Missing concatenation recipe");
            return Value();
        }
        const std::string recipe = method->name == "makeConcat" ? std::string(args.size(), '\x01')
            : dex.getString(static_cast<uint32_t>(site.constants.front().bits));
        size_t argument = 0;
        size_t constant = method->name == "makeConcat" ? 0 : 1;
        std::string result;
        for (char byte : recipe) {
            if (byte == '\x01') {
                if (argument == args.size()) {
                    throwException(kBootstrapError, "Too many argument placeholders in concatenation recipe");
                    return Value();
                }
                result += concatValue(args[argument], site.prototype.parameters[argument]);
                ++argument;
            } else if (byte == '\x02') {
                if (constant == site.constants.size()) {
                    throwException(kBootstrapError, "Too many constant placeholders in concatenation recipe");
                    return Value();
                }
                const auto& entry = site.constants[constant++];
                const Value value = constantValue(dex, entry);
                result += concatValue(value, entry.kind == DexConstantKind::Char ? "C" : "");
            } else result.push_back(byte);
        }
        if (argument != args.size() || constant != site.constants.size()) {
            throwException(kBootstrapError, "Invalid concatenation recipe arity");
            return Value();
        }
        return Value::makeString(result);
    }

    if (method->class_name == "Ljava/lang/invoke/LambdaMetafactory;" &&
        (method->name == "metafactory" || method->name == "altMetafactory")) {
        const auto invalid = [&]() {
            throwException(kBootstrapError, "Invalid lambda bootstrap arguments");
            return Value();
        };
        const bool alternate = method->name == "altMetafactory";
        MethodPrototype erased;
        MethodPrototype instantiated;
        if ((alternate ? site.constants.size() < 4 : site.constants.size() != 3) ||
            site.constants[0].kind != DexConstantKind::MethodType ||
            site.constants[1].kind != DexConstantKind::MethodHandle || site.constants[2].kind != DexConstantKind::MethodType ||
            !dex.getPrototype(static_cast<uint32_t>(site.constants[0].bits), erased) ||
            !dex.getPrototype(static_cast<uint32_t>(site.constants[2].bits), instantiated) ||
            erased.parameters.size() != instantiated.parameters.size() || !reference(site.prototype.return_type)) {
            return invalid();
        }
        std::vector<MethodPrototype> bridges;
        std::vector<std::string> markers;
        bool serializable = false;
        if (alternate) {
            size_t cursor = 3;
            const auto readInt = [&](uint64_t& result) {
                if (cursor >= site.constants.size() || site.constants[cursor].kind != DexConstantKind::Int)
                    return false;
                result = site.constants[cursor++].bits;
                return true;
            };
            uint64_t flags = 0;
            if (!readInt(flags) || flags > 7) return invalid();
            serializable = (flags & 1) != 0;
            if (serializable) markers.emplace_back("Ljava/io/Serializable;");
            if ((flags & 2) != 0) {
                uint64_t count = 0;
                if (!readInt(count) || count > site.constants.size() - cursor) return invalid();
                for (uint64_t i = 0; i < count; ++i) {
                    const auto entry = site.constants[cursor++];
                    if (entry.kind != DexConstantKind::Type) return invalid();
                    auto marker = dex.getType(static_cast<uint32_t>(entry.bits));
                    const auto* definition = dex_bundle_.findClass(marker);
                    if (!reference(marker) || marker.front() != 'L' ||
                        (definition != nullptr && !definition->isInterface())) return invalid();
                    markers.push_back(std::move(marker));
                }
            }
            if ((flags & 4) != 0) {
                uint64_t count = 0;
                if (!readInt(count) || count > site.constants.size() - cursor) return invalid();
                for (uint64_t i = 0; i < count; ++i) {
                    const auto entry = site.constants[cursor++];
                    MethodPrototype bridge;
                    if (entry.kind != DexConstantKind::MethodType ||
                        !dex.getPrototype(static_cast<uint32_t>(entry.bits), bridge) ||
                        bridge.parameters.size() != instantiated.parameters.size()) return invalid();
                    bridges.push_back(std::move(bridge));
                }
            }
            if (cursor != site.constants.size()) return invalid();
        }
        const Value target = constantValue(dex, site.constants[1]);
        const auto* implementation = handleOf(target);
        if (implementation == nullptr ||
            implementation->prototype.parameters.size() != site.prototype.parameters.size() + instantiated.parameters.size()) {
            throwException(kBootstrapError, "Invalid lambda implementation handle");
            return Value();
        }
        auto* lambda = heap_.create<LambdaObject>(site);
        lambda->defining_loader = frame.defining_loader;
        lambda->erased = std::move(erased);
        lambda->bridges = std::move(bridges);
        lambda->markers = std::move(markers);
        lambda->instantiated = std::move(instantiated);
        lambda->captured = std::move(args);
        lambda->target = target;
        lambda->capturing_class = frame.method->class_name;
        lambda->serializable = serializable;
        return Value::makeObject(lambda);
    }

    auto& linked = linked_call_sites_[frame.defining_loader][frame.method];
    const auto cached = linked.find(insn.pc);
    if (cached != linked.end()) {
        if (cached->second.type == ValueType::STRING) {
            throwException(kBootstrapError, cached->second.stringValue());
            return Value();
        }
        return invokeHandle(asJavaObject(cached->second)->getField("target"), site.prototype, args, true);
    }
    const auto implementation = dex_bundle_.findMethod(method->class_name, method->name, method->descriptor);
    if (!implementation || !implementation.method->hasCode()) {
        dynamicError(frame, insn, "Unsupported bootstrap " + method->class_name + "->" + method->name + method->descriptor);
        return Value();
    }
    const auto linkageFailure = [&](const char* message) {
        linked.emplace(insn.pc, Value::makeString(message));
        throwException(kBootstrapError, message);
        return Value();
    };
    auto* lookup = newObject("Ljava/lang/invoke/MethodHandles$Lookup;");
    lookup->defining_loader = frame.defining_loader;
    lookup->setField("lookupName", Value::makeString(frame.method->class_name));
    lookup->setField("lookupModes", Value::makeInt(kFullLookup));
    std::vector<Value> bootstrap_args{Value::makeObject(lookup), Value::makeString(site.name), makeMethodType(site.prototype)};
    for (const auto& constant : site.constants) bootstrap_args.push_back(constantValue(dex, constant));
    if (bootstrap_args.size() != method->parameter_types.size()) {
        return linkageFailure("Unsupported bootstrap argument layout");
    }
    ++execution().initialization_depth;
    const auto invokeBootstrap = [&]() {
        struct ResetDepth {
            size_t& depth;
            ~ResetDepth() { --depth; }
        } reset{execution().initialization_depth};
        auto* bootstrap_loader = loaderForClassName(implementation.method->class_name,
                                                    frame.defining_loader);
        if (execution().exception_pending) return Value();
        if (bootstrap_loader == nullptr) bootstrap_loader = frame.defining_loader;
        return invoke(implementation, bootstrap_args, bootstrap_loader);
    };
    const Value linked_site = invokeBootstrap();
    if (hasError()) return Value();
    if (execution().exception_pending) {
        return linkageFailure("Bootstrap method threw");
    }
    const auto* call_site = asJavaObject(linked_site);
    const Value target = call_site == nullptr || !callSiteClass(call_site->class_name)
        ? Value() : call_site->getField("target");
    const auto* handle = dynamic_cast<const MethodHandleObject*>(asJavaObject(target));
    if (handle == nullptr || handle->prototype.descriptor() != site.prototype.descriptor()) {
        return linkageFailure("Bootstrap did not return a compatible CallSite");
    }
    linked.emplace(insn.pc, linked_site);
    return invokeHandle(target, site.prototype, args, true);
}

} // namespace tvbox
