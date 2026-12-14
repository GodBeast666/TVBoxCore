#include <typeinfo>
#include "interpreter/bytecode_interpreter.h"

#include <algorithm>
#include <string_view>

#include "runtime/java_string.h"
#include "utils/logger.h"

namespace tvbox {
namespace {

constexpr auto kClass = "Ljava/lang/Class;";
constexpr auto kMethod = "Ljava/lang/reflect/Method;";
constexpr auto kField = "Ljava/lang/reflect/Field;";
constexpr auto kConstructor = "Ljava/lang/reflect/Constructor;";
constexpr auto kAccessibleObject = "Ljava/lang/reflect/AccessibleObject;";
constexpr auto kExecutable = "Ljava/lang/reflect/Executable;";
constexpr auto kAnnotatedElement = "Ljava/lang/reflect/AnnotatedElement;";
constexpr auto kAnnotation = "Ljava/lang/annotation/Annotation;";
constexpr auto kAnnotationParameter = "(Ljava/lang/Class;)Ljava/lang/annotation/Annotation;";
constexpr auto kIllegalAccess = "Ljava/lang/IllegalAccessException;";
constexpr auto kIllegalArgument = "Ljava/lang/IllegalArgumentException;";
constexpr auto kNullPointer = "Ljava/lang/NullPointerException;";
constexpr auto kInvocationTarget = "Ljava/lang/reflect/InvocationTargetException;";
constexpr auto kRecordComponent = "Ljava/lang/reflect/RecordComponent;";
constexpr auto kParameterizedType = "Ljava/lang/reflect/ParameterizedType;";
constexpr auto kGenericArrayType = "Ljava/lang/reflect/GenericArrayType;";
constexpr auto kWildcardType = "Ljava/lang/reflect/WildcardType;";
constexpr auto kTypeVariable = "Ljava/lang/reflect/TypeVariable;";
constexpr auto kObject = "Ljava/lang/Object;";
constexpr auto kUnsafe = "Lsun/misc/Unsafe;";
constexpr auto kAllocateInstance = "(Ljava/lang/Class;)Ljava/lang/Object;";

const char* recordReflectionSignature(const std::string& owner, const std::string& name) {
    if (owner == kClass && name == "isRecord") return "()Z";
    if (owner == kClass && name == "getRecordComponents") return "()[Ljava/lang/reflect/RecordComponent;";
    if (owner == kRecordComponent && name == "getName") return "()Ljava/lang/String;";
    if (owner == kRecordComponent && name == "getType") return "()Ljava/lang/Class;";
    return nullptr;
}

class ReflectedMember : public JavaObject {
public:
    ReflectedMember(const char* type, ResolvedMethod method, JavaObject* defining_loader = nullptr)
        : JavaObject(type), method(method), owner(method.method->class_name), name(method.method->name),
          flags(method.method->access_flags), is_static(method.method->is_static),
          target_loader(defining_loader) {}

    explicit ReflectedMember(const FieldInfo& field, JavaObject* defining_loader = nullptr)
        : JavaObject(kField), owner(field.class_name), name(field.name),
          field_type(field.type), flags(field.access_flags), is_static(field.is_static),
          target_loader(defining_loader), field_index(field.field_idx) {}

    ReflectedMember(const std::string& owner, const std::string& name,
                    const std::string& descriptor, bool field, bool is_static)
        : JavaObject(field ? kField : kMethod), owner(owner), name(name),
          field_type(field ? descriptor : ""), native_descriptor(descriptor),
          flags(ACC_PUBLIC | (is_static ? ACC_STATIC : 0)), is_static(is_static),
          native_member(true) {}

    ResolvedMethod method;
    std::string owner, name, field_type;
    uint32_t flags;
    bool is_static;
    bool accessible = false;
    bool native_member = false;
    std::string native_descriptor;
    JavaObject* target_loader = nullptr;
    uint32_t field_index = NO_INDEX;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(target_loader);
        return typeid(*this) == typeid(ReflectedMember);
    }
};

class ReflectedType final : public JavaObject {
public:
    explicit ReflectedType(const char* kind) : JavaObject(kind) {}

    Value raw_type;
    Value owner_type;
    std::vector<Value> arguments;
    std::vector<std::string> bound_signatures;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(raw_type);
        tracer.visit(owner_type);
        for (const auto& value : arguments) tracer.visit(value);
        return typeid(*this) == typeid(ReflectedType);
    }
};

class ReflectedAnnotation final : public JavaObject {
public:
    ReflectedAnnotation(const std::string& type, JavaObject* loader, const DexFile& source,
                        const DexAnnotationValue& annotation)
        : JavaObject(type), dex(source), metadata(annotation) {
        defining_loader = loader;
    }

    const DexFile& dex;
    DexAnnotationValue metadata;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(ReflectedAnnotation);
    }
};

const DexAnnotationValue* annotationElement(const DexFile& dex, const DexAnnotationValue& annotation,
                                           const std::string& name) {
    for (size_t i = 0; i < annotation.names.size(); ++i) {
        if (dex.getString(annotation.names[i]) == name) return &annotation.values[i];
    }
    return nullptr;
}

bool annotationLookup(const MethodInfo& call) {
    return ((call.name == "getAnnotation" || call.name == "getDeclaredAnnotation") &&
            call.descriptor == kAnnotationParameter) ||
           (call.name == "isAnnotationPresent" && call.descriptor == "(Ljava/lang/Class;)Z");
}

std::string_view parentSignatures(std::string_view signature) {
    if (!signature.empty() && signature.front() == '<') {
        unsigned level = 0;
        for (size_t index = 0; index < signature.size(); ++index) {
            if (signature[index] == '<') ++level;
            if (signature[index] == '>' && --level == 0) return signature.substr(index + 1);
        }
        return {};
    }
    return signature;
}

struct CollectionDeclaration {
    const char* superclass;
    std::string signature;
    int modifiers = superclass ? ACC_PUBLIC : ACC_PUBLIC | ACC_ABSTRACT | ACC_INTERFACE;
};

// Generic declarations for the built-in collection types used by the runtime.
const std::unordered_map<std::string, CollectionDeclaration>& collectionSignatures() {
    static const std::unordered_map<std::string, CollectionDeclaration> signatures = {
        {"Ljava/lang/Iterable;", {nullptr, "<T:Ljava/lang/Object;>Ljava/lang/Object;"}},
        {"Ljava/util/Collection;", {nullptr, "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/lang/Iterable<TE;>;"}},
        {"Ljava/util/List;", {nullptr, "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Collection<TE;>;"}},
        {"Ljava/util/Set;", {nullptr, "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Collection<TE;>;"}},
        {"Ljava/util/Queue;", {nullptr, "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Collection<TE;>;"}},
        {"Ljava/util/Deque;", {nullptr, "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Queue<TE;>;"}},
        {"Ljava/util/Map;", {nullptr, "<K:Ljava/lang/Object;V:Ljava/lang/Object;>Ljava/lang/Object;"}},
        {"Ljava/util/AbstractMap;", {kObject,
            "<K:Ljava/lang/Object;V:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Map<TK;TV;>;", ACC_PUBLIC | ACC_ABSTRACT}},
        {"Ljava/util/HashMap;", {"Ljava/util/AbstractMap;",
            "<K:Ljava/lang/Object;V:Ljava/lang/Object;>Ljava/util/AbstractMap<TK;TV;>;"
            "Ljava/util/Map<TK;TV;>;Ljava/lang/Cloneable;Ljava/io/Serializable;"}},
        {"Ljava/util/LinkedHashMap;", {"Ljava/util/HashMap;",
            "<K:Ljava/lang/Object;V:Ljava/lang/Object;>Ljava/util/HashMap<TK;TV;>;Ljava/util/Map<TK;TV;>;"}},
        {"Ljava/util/AbstractCollection;", {kObject,
            "<E:Ljava/lang/Object;>Ljava/lang/Object;Ljava/util/Collection<TE;>;", ACC_PUBLIC | ACC_ABSTRACT}},
        {"Ljava/util/AbstractList;", {"Ljava/util/AbstractCollection;",
            "<E:Ljava/lang/Object;>Ljava/util/AbstractCollection<TE;>;Ljava/util/List<TE;>;", ACC_PUBLIC | ACC_ABSTRACT}},
        {"Ljava/util/ArrayList;", {"Ljava/util/AbstractList;",
            "<E:Ljava/lang/Object;>Ljava/util/AbstractList<TE;>;Ljava/util/List<TE;>;"
            "Ljava/util/RandomAccess;Ljava/lang/Cloneable;Ljava/io/Serializable;"}},
    };
    return signatures;
}

std::optional<DexConstant> classAnnotationMember(const DexFile& dex, const ClassInfo& cls,
                                                 const char* annotation_type, const char* member) {
    const auto annotation = dex.classAnnotation(cls, annotation_type, false);
    if (annotation) {
        if (const auto* value = annotationElement(dex, *annotation, member)) return value->constant;
    }
    return std::nullopt;
}

constexpr auto kInnerClass = "Ldalvik/annotation/InnerClass;";
constexpr int kClassModifiers = ACC_PUBLIC | ACC_PRIVATE | ACC_PROTECTED | ACC_STATIC | ACC_FINAL |
    ACC_INTERFACE | ACC_ABSTRACT | ACC_SYNTHETIC | ACC_ANNOTATION | ACC_ENUM;

std::optional<int> reflectionModifiers(const DexBundle& bundle, const std::string& descriptor) {
    if (const auto* dex = bundle.findDex(descriptor)) {
        const auto* cls = dex->findClass(descriptor);
        const auto inner = classAnnotationMember(*dex, *cls, kInnerClass, "accessFlags");
        const auto flags = inner && inner->kind == DexConstantKind::Int ? inner->bits : cls->access_flags;
        return static_cast<int>(flags & kClassModifiers);
    }
    const auto& collections = collectionSignatures();
    const auto collection = collections.find(descriptor);
    if (collection != collections.end()) return collection->second.modifiers;
    if (descriptor == kObject) return ACC_PUBLIC;
    if (descriptor == "Ljava/lang/String;") return ACC_PUBLIC | ACC_FINAL;
    if (descriptor.size() == 1) return ACC_PUBLIC | ACC_FINAL | ACC_ABSTRACT;
    return std::nullopt;
}

std::optional<std::string> classSimpleName(const DexBundle& bundle, const std::string& descriptor) {
    const auto dims = descriptor.find_first_not_of('[');
    if (dims == std::string::npos) return std::nullopt;
    const auto component = descriptor.substr(dims);
    std::string name;
    if (component.size() == 1) {
        static constexpr std::string_view codes = "VZBCSIJFD";
        static constexpr const char* names[] = {"void", "boolean", "byte", "char", "short", "int", "long", "float", "double"};
        const auto index = codes.find(component.front());
        if (index == std::string_view::npos) return std::nullopt;
        name = names[index];
    } else {
        if (component.front() != 'L' || component.back() != ';') return std::nullopt;
        const auto slash = component.rfind('/');
        const auto start = slash == std::string::npos ? 1 : slash + 1;
        name = component.substr(start, component.size() - 1 - start);
        if (const auto* dex = bundle.findDex(component)) {
            const auto inner = classAnnotationMember(*dex, *dex->findClass(component), kInnerClass, "name");
            if (inner && inner->kind == DexConstantKind::Null) name.clear();
            if (inner && inner->kind == DexConstantKind::String) name = dex->getString(static_cast<uint32_t>(inner->bits));
        } else if (name.find('$') != std::string::npos) {
            // A dollar is also legal in a top-level identifier. Nesting needs metadata.
            return std::nullopt;
        }
    }
    for (size_t i = 0; i < dims; ++i) name += "[]";
    return name;
}

std::string_view takeReferenceType(std::string_view& signature) {
    const auto kind = signature.find_first_not_of('[');
    if (kind == std::string_view::npos) return {};
    if (std::string_view("ZBCSIJFD").find(signature[kind]) != std::string_view::npos && kind > 0) {
        const auto result = signature.substr(0, kind + 1);
        signature.remove_prefix(kind + 1);
        return result;
    }
    if (signature[kind] != 'L' && signature[kind] != 'T') return {};
    unsigned depth = 0;
    for (size_t i = kind + 1; i < signature.size(); ++i) {
        if (signature[i] == '<') ++depth;
        if (signature[i] == '>') {
            if (!depth) return {};
            --depth;
        }
        if (signature[i] == ';' && !depth) {
            const auto result = signature.substr(0, i + 1);
            signature.remove_prefix(i + 1);
            return result;
        }
    }
    return {};
}

struct FormalParameter {
    std::string_view name;
    std::vector<std::string> bounds;
};

std::vector<FormalParameter> formalParameters(std::string_view signature) {
    if (signature.empty() || signature.front() != '<') return {};
    signature.remove_prefix(1);
    std::vector<FormalParameter> parameters;
    while (!signature.empty() && signature.front() != '>') {
        const auto colon = signature.find_first_of(":>");
        if (colon == std::string_view::npos || colon == 0 || signature[colon] != ':') return {};
        auto& parameter = parameters.emplace_back();
        parameter.name = signature.substr(0, colon);
        signature.remove_prefix(colon + 1);
        if (const auto bound = takeReferenceType(signature); !bound.empty()) parameter.bounds.emplace_back(bound);
        while (!signature.empty() && signature.front() == ':') {
            signature.remove_prefix(1);
            const auto bound = takeReferenceType(signature);
            if (bound.empty()) return {};
            parameter.bounds.emplace_back(bound);
        }
    }
    return signature.empty() ? std::vector<FormalParameter>{} : std::move(parameters);
}

std::string_view packageName(std::string_view type) {
    const auto end = type.rfind('/');
    return end == std::string_view::npos ? std::string_view{} : type.substr(0, end);
}

bool nullReference(const Value& value) {
    return value.isNull() || value.type == ValueType::VOID ||
        (value.type == ValueType::INT && value.asInt() == 0);
}

std::string unboxedDescriptor(const Value& value) {
    switch (value.type) {
        case ValueType::BOOLEAN: return "Z";
        case ValueType::BYTE: return "B";
        case ValueType::CHAR: return "C";
        case ValueType::SHORT: return "S";
        case ValueType::INT: return value.asInt() ? "I" : "Ljava/lang/Object;";
        case ValueType::LONG: return "J";
        case ValueType::FLOAT: return "F";
        case ValueType::DOUBLE: return "D";
        default: return "Ljava/lang/Object;";
    }
}

} // namespace

Value BytecodeInterpreter::annotationValue(const DexFile& dex, const DexAnnotationValue& value,
                                           const std::string& descriptor, JavaObject* loader) {
    const auto index = static_cast<uint32_t>(value.constant.bits);
    switch (value.constant.kind) {
        case DexConstantKind::Annotation: {
            const auto& type = dex.getType(index);
            auto* defining_loader = loaderForClassName(type, loader);
            if (execution().exception_pending) return Value();
            return Value::makeObject(heap_.create<ReflectedAnnotation>(type, defining_loader, dex, value));
        }
        case DexConstantKind::Enum: {
            const auto type = dex.getFieldClassName(index);
            auto* defining_loader = loaderForClassName(type, loader);
            if (execution().exception_pending) return Value();
            ensureClassInitialized(type, defining_loader);
            if (execution().exception_pending || hasError()) return Value();
            return staticField(type, dex.getFieldName(index), defining_loader);
        }
        case DexConstantKind::Array: {
            if (descriptor.size() < 2 || descriptor.front() != '[') break;
            const auto size = static_cast<int32_t>(value.values.size());
            auto result = newReflectiveArray(descriptor.substr(1), {size}, loader);
            auto* array = dynamic_cast<JavaArray*>(asJavaObject(result));
            if (!array) return result;
            const auto component = descriptor.substr(1);
            for (size_t i = 0; i < value.values.size(); ++i) {
                array->elements[i] = annotationValue(dex, value.values[i], component, loader);
                if (execution().exception_pending || hasError()) return Value();
            }
            return result;
        }
        default:
            return constantValue(dex, value.constant, loader);
    }
    throwException("Ljava/lang/annotation/AnnotationFormatError;", "Invalid DEX annotation array");
    return Value();
}

Value BytecodeInterpreter::invokeAnnotation(const MethodInfo& method, const std::vector<Value>& args,
                                            bool& handled) {
    handled = false;
    if (args.size() != 1) return Value();
    const auto* annotation = dynamic_cast<const ReflectedAnnotation*>(asJavaObject(args.front()));
    if (!annotation) return Value();
    if (method.name == "annotationType" && method.descriptor == "()Ljava/lang/Class;" &&
        (method.class_name == kAnnotation || method.class_name == annotation->class_name)) {
        handled = true;
        return classObject(annotation->class_name, annotation->defining_loader);
    }
    if (method.class_name != annotation->class_name || method.is_static || !method.is_abstract) return Value();
    handled = true;
    if (const auto* element = annotationElement(annotation->dex, annotation->metadata, method.name)) {
        return annotationValue(annotation->dex, *element, method.return_type, annotation->defining_loader);
    }
    const auto* dex = dex_bundle_.findDex(annotation->class_name);
    const auto* cls = dex ? dex->findClass(annotation->class_name) : nullptr;
    if (cls) {
        const auto defaults = dex->classAnnotation(*cls, "Ldalvik/annotation/AnnotationDefault;", false);
        if (defaults) {
            const auto* elements = annotationElement(*dex, *defaults, "value");
            if (elements && elements->constant.kind == DexConstantKind::Annotation) {
                if (const auto* element = annotationElement(*dex, *elements, method.name)) {
                    return annotationValue(*dex, *element, method.return_type, annotation->defining_loader);
                }
            }
        }
    }
    throwException("Ljava/lang/annotation/IncompleteAnnotationException;", method.name);
    return Value();
}

Value BytecodeInterpreter::classTypeVariable(JavaObject* declaration, std::string_view name) {
    if (!declaration || declaration->class_name != kClass) return Value();
    const std::string key = "$tvbox.typeVariable." + std::string(name);
    const auto cached = declaration->getField(key);
    if (asJavaObject(cached)) return cached;
    const auto owner = declaration->getField("name").asString();
    const auto builtin = collectionSignatures().find(owner);
    const auto signature = builtin == collectionSignatures().end() ? genericSuperclass(owner) : builtin->second.signature;
    for (auto& parameter : formalParameters(signature)) {
        if (parameter.name != name) continue;
        auto* variable = heap_.create<ReflectedType>(kTypeVariable);
        variable->owner_type = Value::makeObject(declaration);
        variable->setField("name", Value::makeString(std::string(name)));
        variable->bound_signatures = std::move(parameter.bounds);
        const auto result = Value::makeObject(variable);
        declaration->setField(key, result);
        return result;
    }
    return Value();
}

Value BytecodeInterpreter::parseGenericType(std::string_view& signature, JavaObject* loader,
                                            JavaObject* declaration, unsigned depth) {
    if (signature.empty() || depth >= 64) return Value();
    const char kind = signature.front();
    signature.remove_prefix(1);
    if (kind == '[') {
        const auto component = parseGenericType(signature, loader, declaration, depth + 1);
        const auto* object = asJavaObject(component);
        if (!object) return Value();
        if (object->class_name == kClass) {
            return classObjectFromLoader("[" + object->getField("name").asString(), loader);
        }
        auto* array = heap_.create<ReflectedType>(kGenericArrayType);
        array->raw_type = component;
        return Value::makeObject(array);
    }
    if (kind == '*' || kind == '+' || kind == '-') {
        Value bound;
        if (kind != '*') {
            bound = parseGenericType(signature, loader, declaration, depth + 1);
            if (!asJavaObject(bound)) return Value();
        }
        auto* wildcard = heap_.create<ReflectedType>(kWildcardType);
        wildcard->raw_type = kind == '+' ? bound : classObject("Ljava/lang/Object;");
        if (kind == '-') wildcard->arguments.push_back(bound);
        return Value::makeObject(wildcard);
    }
    if (kind == 'T') {
        const auto semicolon = signature.find(';');
        if (semicolon == std::string_view::npos || semicolon == 0) return Value();
        const auto name = signature.substr(0, semicolon);
        signature.remove_prefix(semicolon + 1);
        return classTypeVariable(declaration, name);
    }
    if (std::string_view("ZBCSIJFD").find(kind) != std::string_view::npos) return classObject(std::string(1, kind));
    if (kind != 'L') return Value();

    std::string binary_name = "L";
    Value enclosing_type = Value::makeObject(nullptr);
    while (!signature.empty()) {
        const auto separator = signature.find_first_of("<.;");
        if (separator == std::string_view::npos || separator == 0) return Value();
        binary_name.append(signature.substr(0, separator));
        signature.remove_prefix(separator);
        std::vector<Value> arguments;
        if (signature.front() == '<') {
            signature.remove_prefix(1);
            while (!signature.empty() && signature.front() != '>') {
                auto argument = parseGenericType(signature, loader, declaration, depth + 1);
                if (!asJavaObject(argument)) return Value();
                arguments.push_back(std::move(argument));
            }
            if (signature.empty() || arguments.empty()) return Value();
            signature.remove_prefix(1);
        }
        if (signature.empty() || (signature.front() != ';' && signature.front() != '.')) return Value();
        const bool last = signature.front() == ';';
        signature.remove_prefix(1);

        const auto raw_type = classObjectFromLoader(binary_name + ';', loader);
        if (execution().exception_pending) return Value();
        Value type = raw_type;
        if (!arguments.empty() || dynamic_cast<ReflectedType*>(asJavaObject(enclosing_type))) {
            auto* parameterized = heap_.create<ReflectedType>(kParameterizedType);
            parameterized->raw_type = raw_type;
            parameterized->owner_type = enclosing_type;
            if (enclosing_type.isNull()) {
                const auto dollar = binary_name.find_last_of('$');
                const auto slash = binary_name.find_last_of('/');
                if (dollar != std::string::npos && (slash == std::string::npos || dollar > slash)) {
                    parameterized->owner_type = classObjectFromLoader(binary_name.substr(0, dollar) + ';', loader);
                }
            }
            parameterized->arguments = std::move(arguments);
            type = Value::makeObject(parameterized);
        }
        if (last) return type;
        enclosing_type = type;
        binary_name += '$';
    }
    return Value();
}

bool BytecodeInterpreter::reflectionAccess(const std::string& caller, const std::string& owner,
                                           uint32_t flags, const std::string& receiver,
                                           JavaObject* owner_loader,
                                           JavaObject* receiver_loader) {
    const auto* frame = stack().current();
    auto* caller_loader = frame == nullptr ? currentClassLoader() : frame->defining_loader;
    if (owner_loader == nullptr) owner_loader = loaderForClassName(owner, caller_loader);
    if (execution().exception_pending) return false;
    if (caller == owner && caller_loader == owner_loader) return true;
    const auto* cls = bundleForDefinition(owner_loader, owner).findClass(owner);
    const bool same_package = !caller.empty() && caller_loader == owner_loader &&
        packageName(caller) == packageName(owner);
    if (!cls || (flags & ACC_PRIVATE) || (!cls->isPublic() && !same_package)) return false;
    if ((flags & ACC_PUBLIC) || same_package) return true;
    if ((flags & ACC_PROTECTED) == 0) return false;
    JavaObject caller_type(caller);
    caller_type.defining_loader = caller_loader;
    const bool caller_is_subclass = dynamicInstanceOf(Value::makeObject(&caller_type), owner, owner_loader);
    if (!caller_is_subclass) return false;
    if (receiver.empty()) return true;
    JavaObject receiver_type(receiver);
    receiver_type.defining_loader = receiver_loader;
    return dynamicInstanceOf(Value::makeObject(&receiver_type), caller, caller_loader);
}

Value BytecodeInterpreter::invokeReflection(const MethodInfo& call, const std::vector<Value>& args,
                                            bool& handled) {
    handled = false;
    if (args.empty()) return Value();
    auto* receiver = asJavaObject(args.front());
    const auto& api = call.class_name;
    const auto& name = call.name;
    const Value argument = args.size() > 1 ? args[1] : Value();
    const auto fail = [&](const char* type, const char* message) {
        throwException(type, message);
        return Value();
    };
    const auto allocate_guest = [&](const Value& type) -> Value {
        if (nullReference(type)) return fail(kNullPointer, "Missing allocation type");
        const auto* class_object = asJavaObject(type);
        if (!class_object || class_object->class_name != kClass) {
            return fail(kIllegalArgument, "Invalid allocation type");
        }
        const auto descriptor = class_object->getField("name").asString();
        const auto* cls = dex_bundle_.findClass(descriptor);
        auto* loader = loaderForClassObject(class_object);
        if (!loader || !cls || cls->isInterface() || cls->isAbstract() || cls->isEnum()) {
            return fail("Ljava/lang/InstantiationException;", "Cannot allocate guest class");
        }
        ensureClassInitialized(descriptor, loader);
        if (execution().exception_pending || hasError()) return Value();
        auto* instance = newObjectForLoader(descriptor, loader);
        if (!instance) return fail("Ljava/lang/OutOfMemoryError;", "Guest object allocation");
        return Value::makeObject(instance);
    };
    if (api == kUnsafe && name == "allocateInstance" && call.descriptor == kAllocateInstance) {
        handled = true;
        if (nullReference(args.front())) return fail(kNullPointer, "Unsafe receiver");
        return allocate_guest(argument);
    }
    const auto find_annotation = [&](const std::string& owner, JavaObject* owner_loader,
                                     const ReflectedMember* member) -> Value {
        if (nullReference(argument)) return fail(kNullPointer, "Missing annotation type");
        const auto* annotation_class = asJavaObject(argument);
        if (!annotation_class || annotation_class->class_name != kClass) {
            return fail(kIllegalArgument, "Invalid annotation type");
        }
        const auto type = annotation_class->getField("name").asString();
        const bool presence = name == "isAnnotationPresent";
        const auto absent = presence ? Value::makeBool(false) : Value::makeObject(nullptr);
        const auto* dex = dex_bundle_.findDex(owner);
        const auto* cls = dex ? dex->findClass(owner) : nullptr;
        if (!cls) return absent;
        const auto* type_dex = dex_bundle_.findDex(type);
        const auto* type_cls = type_dex ? type_dex->findClass(type) : nullptr;
        if (type_cls && loaderForClassName(type, owner_loader) != loaderForClassObject(annotation_class)) {
            return absent;
        }
        if (execution().exception_pending) return Value();
        const bool field = member && member->class_name == kField;
        if (member && !field && !member->method) return absent;
        auto metadata = member ? dex->memberAnnotation(*cls, field,
            field ? member->field_index : member->method.method->method_idx, type)
            : dex->classAnnotation(*cls, type);
        if (!member && !metadata && name != "getDeclaredAnnotation" && !cls->isInterface() &&
            type_cls && type_dex->classAnnotation(*type_cls, "Ljava/lang/annotation/Inherited;")) {
            for (size_t remaining = dex_bundle_.classNames().size(); remaining && !cls->super_name.empty(); --remaining) {
                const auto parent = cls->super_name;
                dex = dex_bundle_.findDex(parent);
                cls = dex ? dex->findClass(parent) : nullptr;
                if (!cls) break;
                owner_loader = loaderForClassName(parent, owner_loader);
                if (execution().exception_pending) return Value();
                const auto* annotation_loader = loaderForClassName(type, owner_loader);
                if (execution().exception_pending) return Value();
                if (annotation_loader != loaderForClassObject(annotation_class)) continue;
                if ((metadata = dex->classAnnotation(*cls, type))) break;
            }
        }
        if (!metadata) return absent;
        if (presence) return Value::makeBool(true);
        return annotationValue(*dex, *metadata, type, owner_loader);
    };
    if (const auto* type = dynamic_cast<const ReflectedType*>(receiver)) {
        if (type->class_name == kTypeVariable && api == kTypeVariable) {
            if (name == "getGenericDeclaration") {
                handled = true;
                return type->owner_type;
            }
            if (name == "getName" || name == "getTypeName") {
                handled = true;
                return type->getField("name");
            }
            if (name == "getBounds") {
                handled = true;
                auto* declaration = asJavaObject(type->owner_type);
                auto* loader = loaderForClassObject(declaration);
                auto* array = newArray(ValueType::OBJECT, std::max(size_t{1}, type->bound_signatures.size()));
                if (!array) return fail("Ljava/lang/OutOfMemoryError;", "Type variable bounds");
                array->class_name = "[Ljava/lang/reflect/Type;";
                if (type->bound_signatures.empty()) array->elements.front() = classObject(kObject);
                for (size_t i = 0; i < type->bound_signatures.size(); ++i) {
                    std::string_view signature = type->bound_signatures[i];
                    auto bound = parseGenericType(signature, loader, declaration);
                    if (execution().exception_pending) return Value();
                    if (!asJavaObject(bound) || !signature.empty()) {
                        return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "Type variable bound");
                    }
                    array->elements[i] = std::move(bound);
                }
                return Value::makeArray(array);
            }
        }
        if ((type->class_name == kParameterizedType && name == "getRawType") ||
            (type->class_name == kGenericArrayType && name == "getGenericComponentType")) {
            handled = true;
            return type->raw_type;
        }
        if (type->class_name == kParameterizedType && name == "getOwnerType") {
            handled = true;
            return type->owner_type;
        }
        const bool lower = type->class_name == kWildcardType && name == "getLowerBounds";
        const bool upper = type->class_name == kWildcardType && name == "getUpperBounds";
        if (lower || upper || (type->class_name == kParameterizedType && name == "getActualTypeArguments")) {
            handled = true;
            auto* array = newArray(ValueType::OBJECT, upper ? 1 : type->arguments.size());
            if (!array) return fail("Ljava/lang/OutOfMemoryError;", "Generic type arguments");
            array->class_name = "[Ljava/lang/reflect/Type;";
            if (upper) array->elements[0] = type->raw_type;
            else array->elements = type->arguments;
            return Value::makeArray(array);
        }
    }
    if (api == "Ljava/lang/reflect/Array;" && name == "newInstance" && args.size() == 2) {
        handled = true;
        if (nullReference(args[0])) return fail(kNullPointer, "Missing array component type");
        if (!receiver || receiver->class_name != kClass) return fail(kIllegalArgument, "Invalid array component type");
        const auto component = receiver->getField("name").asString();
        auto* component_loader = loaderForClassObject(receiver);
        if (call.descriptor == "(Ljava/lang/Class;I)Ljava/lang/Object;") {
            return newReflectiveArray(component, {argument.asInt()}, component_loader);
        }
        if (nullReference(argument)) return fail(kNullPointer, "Missing array dimensions");
        const auto* sizes = dynamic_cast<const JavaArray*>(asJavaObject(argument));
        if (!sizes || sizes->elements.size() > 255) return fail(kIllegalArgument, "Invalid array dimensions");
        std::vector<int32_t> dimensions;
        dimensions.reserve(sizes->elements.size());
        for (const auto& length : sizes->elements) dimensions.push_back(length.asInt());
        return newReflectiveArray(component, dimensions, component_loader);
    }
    if (api == kInvocationTarget && receiver && (name == "getCause" || name == "getTargetException")) {
        handled = true;
        return receiver->getField("target");
    }

    if ((api == kClass || api == kAnnotatedElement) && receiver && receiver->class_name == kClass) {
        const auto class_name = receiver->getField("name").asString();
        if (annotationLookup(call)) {
            handled = true;
            return find_annotation(class_name, loaderForClassObject(receiver), nullptr);
        }
        if (api != kClass) return Value();
        const auto* cls = dex_bundle_.findClass(class_name);
        const auto builtin = collectionSignatures().find(class_name);
        const bool builtin_collection = builtin != collectionSignatures().end();
        if (name == "getTypeParameters" || name == "getInterfaces" || name == "getGenericInterfaces") {
            handled = true;
            const auto signature = builtin_collection ? builtin->second.signature : genericSuperclass(class_name);
            std::vector<Value> values;
            auto* loader = loaderForClassObject(receiver);
            const char* array_type = "[Ljava/lang/reflect/TypeVariable;";
            if (name == "getTypeParameters") {
                for (const auto& parameter : formalParameters(signature)) {
                    values.push_back(classTypeVariable(receiver, parameter.name));
                }
            } else {
                const bool generic = name == "getGenericInterfaces";
                array_type = generic ? "[Ljava/lang/reflect/Type;" : "[Ljava/lang/Class;";
                std::vector<std::string> interfaces;
                if (cls) interfaces = cls->interfaces;
                if (!class_name.empty() && class_name.front() == '[') {
                    interfaces = {"Ljava/lang/Cloneable;", "Ljava/io/Serializable;"};
                }
                if (builtin_collection || (generic && !signature.empty())) {
                    auto parents = parentSignatures(signature);
                    if (takeReferenceType(parents).empty()) {
                        return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "Superclass signature");
                    }
                    while (!parents.empty()) {
                        auto interface = takeReferenceType(parents);
                        if (interface.empty()) {
                            return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "Interface signature");
                        }
                        if (!generic) {
                            const auto parameters = interface.find('<');
                            const auto raw = parameters == std::string_view::npos ? std::string(interface)
                                : std::string(interface.substr(0, parameters)) + ';';
                            values.push_back(classObjectFromLoader(raw, loader));
                        } else {
                            auto type = parseGenericType(interface, loader, receiver);
                            if (execution().exception_pending) return Value();
                            if (!asJavaObject(type) || !interface.empty()) {
                                return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "Interface signature");
                            }
                            values.push_back(std::move(type));
                        }
                    }
                } else {
                    for (const auto& interface : interfaces) values.push_back(classObjectFromLoader(interface, loader));
                }
            }
            if (execution().exception_pending) return Value();
            auto* array = newArray(ValueType::OBJECT, values.size());
            if (!array) return fail("Ljava/lang/OutOfMemoryError;", "Class generic metadata array");
            array->class_name = array_type;
            array->elements = std::move(values);
            return Value::makeArray(array);
        }
        if (name == "getDeclaredFields") {
            handled = true;
            const auto count = cls ? cls->instance_fields.size() + cls->static_fields.size() : 0;
            auto* array = newArray(ValueType::OBJECT, count);
            if (!array) return fail("Ljava/lang/OutOfMemoryError;", "Declared fields");
            array->class_name = "[Ljava/lang/reflect/Field;";
            if (cls) {
                auto* loader = loaderForClassObject(receiver);
                size_t index = 0;
                for (const auto* fields : {&cls->instance_fields, &cls->static_fields}) {
                    for (const auto& field : *fields) {
                        array->elements[index++] = Value::makeObject(heap_.create<ReflectedMember>(field, loader));
                    }
                }
            }
            return Value::makeArray(array);
        }
        if (name == "getSimpleName") {
            const auto simple = classSimpleName(dex_bundle_, class_name);
            if (!simple) return Value();
            handled = true;
            return Value::makeString(*simple);
        }
        if (name == "getModifiers") {
            const auto offset = class_name.find_first_not_of('[');
            if (offset == std::string::npos) return Value();
            const auto modifiers = reflectionModifiers(dex_bundle_, class_name.substr(offset));
            if (!modifiers) {
                TVBOX_LOGD("reflect", "Class modifiers unavailable for %s", class_name.c_str());
                return Value();
            }
            handled = true;
            constexpr int visibility = ACC_PUBLIC | ACC_PRIVATE | ACC_PROTECTED;
            return Value::makeInt(offset == 0 ? *modifiers : ((*modifiers & visibility) | ACC_ABSTRACT | ACC_FINAL));
        }
        if (name == "isAnonymousClass" || name == "isLocalClass" || name == "getDeclaringClass") {
            handled = true;
            if (cls) {
                const auto& dex = *dex_bundle_.findDex(class_name);
                const auto inner_name = classAnnotationMember(dex, *cls, kInnerClass, "name");
                if (inner_name) {
                    if (name == "isAnonymousClass") return Value::makeBool(inner_name->kind == DexConstantKind::Null);
                    if (name == "isLocalClass") {
                        const auto method = classAnnotationMember(dex, *cls, "Ldalvik/annotation/EnclosingMethod;", "value");
                        return Value::makeBool(inner_name->kind == DexConstantKind::String && method &&
                                               method->kind == DexConstantKind::Method);
                    }
                    const auto owner = classAnnotationMember(dex, *cls, "Ldalvik/annotation/EnclosingClass;", "value");
                    if (owner && owner->kind == DexConstantKind::Type && inner_name->kind == DexConstantKind::String) {
                        return classObjectFromLoader(dex.getType(static_cast<uint32_t>(owner->bits)), loaderForClassObject(receiver));
                    }
                }
            }
            return name == "getDeclaringClass" ? Value::makeObject(nullptr) : Value::makeBool(false);
        }
        if ((name == "getSuperclass" || name == "getGenericSuperclass") && (cls || builtin_collection || class_name.size() == 1 ||
            class_name == "Ljava/lang/Object;" || (!class_name.empty() && class_name.front() == '['))) {
            handled = true;
            const std::string parent_type = builtin_collection
                ? std::string(builtin->second.superclass ? builtin->second.superclass : "")
                : cls && !cls->isInterface() ? cls->super_name : std::string();
            if (!parent_type.empty()) {
                auto* loader = loaderForClassObject(receiver);
                if (name == "getGenericSuperclass") {
                    const auto signature = builtin_collection ? builtin->second.signature : genericSuperclass(class_name);
                    if (!signature.empty()) {
                        auto parent = parentSignatures(signature);
                        const auto result = parseGenericType(parent, loader, receiver);
                        if (execution().exception_pending || asJavaObject(result)) return result;
                        return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "DEX superclass signature");
                    }
                }
                return classObjectFromLoader(parent_type, loader);
            }
            if (!class_name.empty() && class_name.front() == '[') return classObject("Ljava/lang/Object;");
            return Value::makeObject(nullptr);
        }
        if (name == "getSuperclass" || name == "getGenericSuperclass") {
            TVBOX_LOGD("reflect", "Superclass metadata unavailable for %s", class_name.c_str());
        }
        if (name == "isInterface" && (cls || builtin_collection)) {
            handled = true;
            return Value::makeBool(builtin_collection ? builtin->second.superclass == nullptr : cls->isInterface());
        }
        if (name == "isRecord" || name == "getRecordComponents") {
            handled = true;
            const bool record = cls && cls->super_name == "Ljava/lang/Record;";
            if (name == "isRecord") return Value::makeBool(record);
            if (!record) return Value::makeObject(nullptr);
            return fail("Ljava/lang/UnsupportedOperationException;", "DEX record component metadata");
        }
        if (name == "isArray" || name == "isPrimitive" || name == "getComponentType") {
            handled = true;
            const bool array = !class_name.empty() && class_name.front() == '[';
            if (name == "isArray") return Value::makeBool(array);
            if (name == "isPrimitive") return Value::makeBool(class_name.size() == 1);
            return array ? classObject(class_name.substr(1), loaderForClassObject(receiver))
                         : Value::makeObject(nullptr);
        }
        if (name == "isAssignableFrom" || name == "isInstance") {
            handled = true;
            if (name == "isInstance") {
                return Value::makeBool(class_name.size() > 1 &&
                    dynamicInstanceOf(argument, class_name, loaderForClassObject(receiver)));
            }
            const auto* source = asJavaObject(argument);
            if (!source) return fail(kNullPointer, "Missing source class");
            const auto source_name = source->getField("name").asString();
            if (class_name.size() == 1 || source_name.size() == 1) {
                return Value::makeBool(class_name == source_name);
            }
            JavaObject instance(source_name);
            instance.defining_loader = loaderForClassObject(source);
            return Value::makeBool(dynamicInstanceOf(Value::makeObject(&instance), class_name,
                                                      loaderForClassObject(receiver)));
        }
        const bool field = name == "getDeclaredField" || name == "getField";
        const bool constructor = name == "getDeclaredConstructor" || name == "getConstructor";
        const bool method = name == "getDeclaredMethod" || name == "getMethod";
        if (!field && !constructor && !method) return Value();
        handled = true;
        const bool declared = name.compare(0, 11, "getDeclared") == 0;
        if (!constructor && nullReference(argument)) return fail(kNullPointer, "Reflection member name");
        const auto member_name = constructor ? "<init>" : javaStringOf(argument);
        auto* target_loader = loaderForClassObject(receiver);
        const auto parameter_types = constructor ? argument : args.size() > 2 ? args[2] : Value();
        std::vector<std::string> parameters;
        std::vector<JavaObject*> parameter_loaders;
        if (!field && !nullReference(parameter_types)) {
            const auto* array = dynamic_cast<const JavaArray*>(asJavaObject(parameter_types));
            if (!array) return fail(kIllegalArgument, "Reflection parameter types");
            for (const auto& value : array->elements) {
                const auto* type = asJavaObject(value);
                if (!type || type->class_name != kClass) return fail(kNullPointer, "Reflection parameter class");
                parameters.push_back(type->getField("name").asString());
                parameter_loaders.push_back(loaderForClassObject(type));
            }
        }
        // Bootstrap fields backed by the same Android profile as sget. Guest
        // definitions retain their own field metadata and loader identity.
        if (field && !dex_bundle_.findClass(class_name)) {
            Value constant;
            if (class_name == "Landroid/os/Build;") {
                constant = staticField(class_name, member_name);
            } else if (class_name == "Landroid/os/Build$VERSION;" && member_name == "SDK_INT") {
                constant = Value::makeInt(30);
            }
            if (constant.type != ValueType::VOID) {
                const char* type = constant.type == ValueType::INT ? "I" :
                                   constant.type == ValueType::ARRAY ? "[Ljava/lang/String;" : "Ljava/lang/String;";
                auto* member = heap_.create<ReflectedMember>(class_name, member_name, type, true, true);
                member->flags |= ACC_FINAL;
                member->setField("constant", constant);
                return Value::makeObject(member);
            }
        }
        if (class_name == kUnsafe && declared && field && member_name == "theUnsafe") {
            auto* member = heap_.create<ReflectedMember>(class_name, member_name, kUnsafe, true, true);
            member->flags = ACC_PRIVATE | ACC_STATIC | ACC_FINAL;
            return Value::makeObject(member);
        }
        if (class_name == kUnsafe && method && member_name == "allocateInstance" &&
            parameters == std::vector<std::string>{kClass}) {
            return Value::makeObject(heap_.create<ReflectedMember>(
                class_name, member_name, kAllocateInstance, false, false));
        }
        if (class_name == "Landroid/app/ActivityThread;" && method &&
            member_name == "currentActivityThread" && parameters.empty()) {
            return Value::makeObject(heap_.create<ReflectedMember>(class_name, member_name,
                                                                    "()Landroid/app/ActivityThread;", false, true));
        }
        if (class_name == "Landroid/app/ActivityThread;" && method &&
            member_name == "currentApplication" && parameters.empty()) {
            return Value::makeObject(heap_.create<ReflectedMember>(class_name, member_name,
                                                                    "()Landroid/app/Application;", false, true));
        }
        if (class_name == "Landroid/app/ActivityThread;" && field &&
            member_name == "mActivities") {
            return Value::makeObject(heap_.create<ReflectedMember>(class_name, member_name,
                                                                    "Ljava/util/Map;", true, false));
        }
        if (class_name == "Landroid/app/ActivityThread$ActivityClientRecord;" && field &&
            (member_name == "paused" || member_name == "activity")) {
            return Value::makeObject(heap_.create<ReflectedMember>(
                class_name, member_name,
                member_name == "paused" ? "Z" : "Landroid/app/Activity;", true, false));
        }
        if (method && parameters.empty()) {
            if (const auto* signature = recordReflectionSignature(class_name, member_name)) {
                return Value::makeObject(heap_.create<ReflectedMember>(class_name, member_name,
                                                                       signature, false, false));
            }
        }
        std::unordered_set<std::string> visited;
        std::vector<std::string> pending{class_name};
        while (!pending.empty()) {
            auto owner = std::move(pending.back());
            pending.pop_back();
            if (!visited.insert(owner).second) continue;
            const auto& bundle = bundleForDefinition(target_loader, owner);
            const auto* cls = bundle.findClass(owner);
            const auto* dex = bundle.findDex(owner);
            if (!cls || !dex) continue;
            if (field) {
                for (const auto* fields : {&cls->instance_fields, &cls->static_fields}) {
                    for (const auto& entry : *fields) {
                        if (entry.name == member_name && (declared || (entry.access_flags & ACC_PUBLIC))) {
                            auto* member_loader = loaderForClassName(owner, target_loader);
                            if (execution().exception_pending) return Value();
                            if (member_loader == nullptr) member_loader = target_loader;
                            return Value::makeObject(heap_.create<ReflectedMember>(entry, member_loader));
                        }
                    }
                }
            } else {
                const MethodInfo* best = nullptr;
                for (const auto* methods : {&cls->direct_methods, &cls->virtual_methods}) {
                    for (const auto index : *methods) {
                        const auto* candidate = dex->getMethod(index);
                        if (!candidate || candidate->name != member_name || candidate->parameter_types != parameters ||
                            (!declared && !candidate->isPublic())) continue;
                        bool parameter_identity_matches = true;
                        for (size_t parameter = 0; parameter < parameters.size(); ++parameter) {
                            auto* resolved_loader = loaderForClassName(parameters[parameter], target_loader);
                            if (execution().exception_pending) return Value();
                            if (resolved_loader != parameter_loaders[parameter]) {
                                parameter_identity_matches = false;
                                break;
                            }
                        }
                        if (!parameter_identity_matches) continue;
                        if (!best || dynamicTypeMatches(candidate->return_type, best->return_type)) best = candidate;
                    }
                }
                if (best) {
                    auto* member_loader = loaderForClassName(owner, target_loader);
                    if (execution().exception_pending) return Value();
                    if (member_loader == nullptr) member_loader = target_loader;
                    return Value::makeObject(heap_.create<ReflectedMember>(
                        constructor ? kConstructor : kMethod, ResolvedMethod{dex, best}, member_loader));
                }
            }
            if (declared || constructor) break;
            if (!field) pending.insert(pending.end(), cls->interfaces.rbegin(), cls->interfaces.rend());
            if (!cls->super_name.empty()) pending.push_back(cls->super_name);
            if (field) pending.insert(pending.end(), cls->interfaces.rbegin(), cls->interfaces.rend());
        }
        // The Guard payload requests this host method through its desktop ABI.
        if (method && dex_bundle_.guardConfig() && class_name == "Lcom/github/catvod/spider/DexNative;" &&
            member_name == u8"\u0ab5\u0ab5\u0ab5\u0ab5\u0ab5\u0ab5\u0ab5" &&
            parameters == std::vector<std::string>{"Ljava/lang/String;"}) {
            const auto target = dex_bundle_.declaredMethod(class_name, "decrypt", "(Ljava/lang/String;)Ljava/lang/String;");
            if (target && target.method->is_static && target.method->is_native && target.method->isPublic()) {
                return Value::makeObject(heap_.create<ReflectedMember>(kMethod, target, target_loader));
            }
        }
        TVBOX_LOGD("reflection", "%s %s.%s params=%zu", field ? "field" : method ? "method" : "constructor",
                   class_name.c_str(), member_name.c_str(), parameters.size());
        return fail(field ? "Ljava/lang/NoSuchFieldException;" : "Ljava/lang/NoSuchMethodException;", "DEX member missing");
    }

    if (api == kRecordComponent && receiver && recordReflectionSignature(api, name)) {
        handled = true;
        return receiver->getField(name == "getName" ? "name" : "type");
    }
    if (api != kField && api != kMethod && api != kConstructor && api != kAccessibleObject &&
        api != kExecutable && api != kAnnotatedElement) return Value();
    auto* member = dynamic_cast<ReflectedMember*>(receiver);
    if (!member) return Value();
    handled = true;
    if (annotationLookup(call)) return find_annotation(member->owner, member->target_loader, member);
    const auto* caller_frame = stack().current();
    const auto caller = caller_frame ? caller_frame->method->class_name : std::string();
    const bool constructor = member->class_name == kConstructor;
    const bool field = member->class_name == kField;
    if (member->native_member) {
        if (member->owner == kUnsafe) {
            if (field && name == "get") {
                if (!member->accessible) return fail(kIllegalAccess, "Unsafe field access");
                auto holder = classObject(kUnsafe);
                auto* class_object = asJavaObject(holder);
                auto singleton = class_object->getField("theUnsafe");
                if (nullReference(singleton)) {
                    auto* object = newObject(kUnsafe);
                    if (!object) return fail("Ljava/lang/OutOfMemoryError;", "Unsafe object allocation");
                    singleton = Value::makeObject(object);
                    class_object->setField("theUnsafe", singleton);
                }
                return singleton;
            }
            if (!field && name == "invoke") {
                if (nullReference(argument)) return fail(kNullPointer, "Reflection receiver");
                if (classNameOf(argument) != kUnsafe) return fail(kIllegalArgument, "Reflection receiver type");
                const auto* arguments = args.size() > 2
                    ? dynamic_cast<const JavaArray*>(asJavaObject(args[2])) : nullptr;
                if (!arguments || arguments->length() != 1) return fail(kIllegalArgument, "Reflection argument count");
                const auto result = allocate_guest(arguments->elements.front());
                if (execution().exception_pending) {
                    const auto cause = execution().pending_exception;
                    throwException(kInvocationTarget, "Reflective invocation threw");
                    if (auto* wrapper = asJavaObject(execution().pending_exception)) wrapper->setField("target", cause);
                    return Value();
                }
                return result;
            }
        }
        if (const auto* signature = recordReflectionSignature(member->owner, member->name)) {
            if (name == "getReturnType") return classObject(std::string(signature + 2));
            if (name == "getParameterCount") return Value::makeInt(0);
            if (name == "getParameterTypes") {
                auto* types = newArray(ValueType::OBJECT, 0);
                types->class_name = "[Ljava/lang/Class;";
                return Value::makeArray(types);
            }
            if (name == "invoke") {
                if (nullReference(argument)) return fail(kNullPointer, "Reflection receiver");
                if (classNameOf(argument) != member->owner) return fail(kIllegalArgument, "Reflection receiver type");
                const auto values = args.size() > 2 ? args[2] : Value();
                const auto* array = dynamic_cast<const JavaArray*>(asJavaObject(values));
                if (!nullReference(values) && (!array || array->length() != 0)) {
                    return fail(kIllegalArgument, "Reflection argument count");
                }
                MethodInfo call;
                call.class_name = member->owner;
                call.name = member->name;
                call.descriptor = signature;
                bool called = false;
                const auto result = invokeReflection(call, {argument}, called);
                if (execution().exception_pending) {
                    const auto cause = execution().pending_exception;
                    throwException(kInvocationTarget, "Reflective invocation threw");
                    if (auto* wrapper = asJavaObject(execution().pending_exception)) wrapper->setField("target", cause);
                    return Value();
                }
                Value boxed;
                adaptDynamicValue(result, signature + 2, "Ljava/lang/Object;", boxed);
                return boxed;
            }
        }
        if (field && !member->is_static && name == "get" && member->owner != kUnsafe) {
            auto* target_object = asJavaObject(argument);
            if (!target_object) return fail(kNullPointer, "Reflection receiver");
            const auto value = target_object->getField(member->name);
            if (member->field_type.size() != 1) return value;
            Value boxed;
            if (!adaptDynamicValue(value, member->field_type, "Ljava/lang/Object;", boxed))
                return fail(kIllegalArgument, "Reflection field type");
            return boxed;
        }
        if (!field && name == "invoke") {
            if (member->name == "currentApplication") return application();
            if (member->name == "currentActivityThread") {
                auto* thread = newObject(member->owner);
                auto* records = newMap();
                auto* record = newObject("Landroid/app/ActivityThread$ActivityClientRecord;");
                auto* activity = newObject("Landroid/app/Activity;");
                record->setField("paused", Value::makeBool(false));
                record->setField("activity", Value::makeObject(activity));
                records->put("tvbox", Value::makeObject(record));
                thread->setField("mActivities", Value::makeObject(records));
                return Value::makeObject(thread);
            }
        }
    }
    if (name == "getName") {
        auto display = constructor ? member->owner.substr(1, member->owner.size() - 2) : member->name;
        if (constructor) std::replace(display.begin(), display.end(), '/', '.');
        return Value::makeString(display);
    }
    if (name == "getDeclaringClass") return classObject(member->owner, member->target_loader);
    if (name == "getModifiers") return Value::makeInt(member->flags & 0xffff);
    if (name == "isSynthetic") return Value::makeBool((member->flags & ACC_SYNTHETIC) != 0);
    if (name == "isEnumConstant" && field) return Value::makeBool((member->flags & ACC_ENUM) != 0);
    if (name == "getType" && field) {
        return classObjectFromLoader(member->field_type, member->target_loader);
    }
    if (name == "getGenericType" && field) {
        const auto* cls = bundleForDefinition(member->target_loader, member->owner).findClass(member->owner);
        const auto* dex = bundleForDefinition(member->target_loader, member->owner).findDex(member->owner);
        const auto signature = cls && dex ? dex->fieldAnnotationString(*cls, member->field_index,
            "Ldalvik/annotation/Signature;", "value") : std::string();
        if (signature.empty()) return classObjectFromLoader(member->field_type, member->target_loader);
        std::string_view descriptor = signature;
        auto* declaration = asJavaObject(classObject(member->owner, member->target_loader));
        const auto result = parseGenericType(descriptor, member->target_loader, declaration);
        if (execution().exception_pending || (asJavaObject(result) && descriptor.empty())) return result;
        return fail("Ljava/lang/reflect/GenericSignatureFormatError;", "DEX field signature");
    }
    if (name == "getReturnType" && member->method) {
        return classObjectFromLoader(member->method.method->return_type, member->target_loader);
    }
    if ((name == "getParameterCount" || name == "getParameterTypes") && member->method) {
        const auto& types = member->method.method->parameter_types;
        if (name == "getParameterCount") return Value::makeInt(static_cast<int32_t>(types.size()));
        auto* array = newArray(ValueType::OBJECT, types.size());
        if (!array) return fail("Ljava/lang/OutOfMemoryError;", "Reflection parameter types");
        array->class_name = "[Ljava/lang/Class;";
        for (size_t i = 0; i < types.size(); ++i) {
            array->elements[i] = classObjectFromLoader(types[i], member->target_loader);
        }
        return Value::makeArray(array);
    }
    if (name == "isAccessible") return Value::makeBool(member->accessible);
    if (name == "setAccessible" || name == "trySetAccessible") {
        // Spider classes in this interpreter share one unnamed module.
        member->accessible = name == "trySetAccessible" || argument.asBool();
        return name == "trySetAccessible" ? Value::makeBool(true) : Value();
    }

    const auto receiver_class = classNameOf(argument);
    const bool requires_receiver = !constructor && !member->is_static;
    const bool compatible = !requires_receiver ||
        dynamicInstanceOf(argument, member->owner, member->target_loader);
    auto* receiver_object = asJavaObject(argument);
    const bool permitted = (member->native_member && member->owner != kUnsafe) || member->accessible || reflectionAccess(caller, member->owner, member->flags,
        requires_receiver ? receiver_class : std::string(), member->target_loader,
        requires_receiver && receiver_object != nullptr ? receiver_object->defining_loader : nullptr);
    if (execution().exception_pending) return Value();
    if (name == "canAccess") {
        if (!compatible || (!requires_receiver && !nullReference(argument))) {
            return fail(kIllegalArgument, "Reflection canAccess receiver");
        }
        return Value::makeBool(permitted);
    }
    static const std::unordered_map<std::string, std::string> primitive_accessors = {
        {"Boolean", "Z"}, {"Byte", "B"}, {"Short", "S"}, {"Char", "C"},
        {"Int", "I"}, {"Long", "J"}, {"Float", "F"}, {"Double", "D"},
    };
    const auto suffix = name.size() >= 3 ? primitive_accessors.find(name.substr(3)) : primitive_accessors.end();
    const bool typed = suffix != primitive_accessors.end();
    const bool field_get = field && (name == "get" || (typed && name.compare(0, 3, "get") == 0));
    const bool field_set = field && (name == "set" || (typed && name.compare(0, 3, "set") == 0));
    if (!field_get && !field_set && !(name == "invoke" && !field && !constructor) &&
        !(name == "newInstance" && constructor)) {
        throwException("Ljava/lang/UnsupportedOperationException;", api + "->" + name + call.descriptor);
        return Value();
    }
    if (requires_receiver && nullReference(argument)) return fail(kNullPointer, "Reflection receiver");
    if (!compatible) return fail(kIllegalArgument, "Reflection receiver type");
    if (!permitted) return fail(kIllegalAccess, "Reflection member access");

    const auto convert = [&](const Value& input, const std::string& type, Value& output) {
        const auto component_offset = type.find_first_not_of('[');
        const auto component_type = component_offset == std::string::npos
            ? type : type.substr(component_offset);
        if (!nullReference(input) && dex_bundle_.findClass(component_type) != nullptr &&
            !dynamicInstanceOf(input, type, member->target_loader)) {
            throwException(kIllegalArgument, "Reflection argument class loader mismatch");
            return false;
        }
        if (adaptDynamicValue(input, unboxedDescriptor(input), type, output)) return true;
        throwException(kIllegalArgument, "Reflection argument type");
        return false;
    };
    if (field) {
        if (typed && member->field_type.size() != 1) return fail(kIllegalArgument, "Reflection primitive field access");
        const auto key = member->owner + "->" + member->name + ':' + member->field_type;
        auto* object = asJavaObject(argument);
        if (member->is_static) {
            ensureClassInitialized(member->owner, member->target_loader);
            if (execution().exception_pending || hasError()) return Value();
        }
        if (field_set) {
            if ((member->flags & ACC_FINAL) && (!member->accessible || member->is_static)) {
                return fail(kIllegalAccess, "Reflection final field");
            }
            Value converted;
            if (args.size() < 3) return fail(kIllegalArgument, "Reflection field argument count");
            if (typed) {
                if (!adaptDynamicValue(args[2], suffix->second, member->field_type, converted)) {
                    return fail(kIllegalArgument, "Reflection field type");
                }
            } else if (!convert(args[2], member->field_type, converted)) return Value();
            if (member->is_static) staticField(member->owner, member->name, member->target_loader) = converted;
            else object->setField(key, converted);
            return Value();
        }
        auto value = member->native_member ? member->getField("constant") : Value();
        if (value.type == ValueType::VOID) {
            value = member->is_static ? staticField(member->owner, member->name, member->target_loader)
                                      : object->getField(key);
        }
        if (value.type == ValueType::VOID) adaptDynamicValue(value, "V", member->field_type, value);
        Value boxed;
        if (!adaptDynamicValue(value, member->field_type, typed ? suffix->second : "Ljava/lang/Object;", boxed)) {
            return fail(kIllegalArgument, "Reflection field type");
        }
        return boxed;
    }

    auto target = member->method;
    const auto values = constructor ? argument : args.size() > 2 ? args[2] : Value();
    const auto* array = dynamic_cast<const JavaArray*>(asJavaObject(values));
    const auto& types = target.method->parameter_types;
    if ((!array && !nullReference(values)) || (array ? array->length() : 0) != types.size()) {
        return fail(kIllegalArgument, "Reflection argument count");
    }
    std::vector<Value> parameters;
    if (requires_receiver) parameters.push_back(argument);
    for (size_t index = 0; index < types.size(); ++index) {
        Value converted;
        if (!convert(array->elements[index], types[index], converted)) return Value();
        parameters.push_back(std::move(converted));
    }
    Value instance;
    if (constructor) {
        const auto* cls = bundleForDefinition(member->target_loader, member->owner).findClass(member->owner);
        if (!cls || cls->isAbstract() || cls->isInterface()) return fail("Ljava/lang/InstantiationException;", "Reflection constructor");
        if (cls->isEnum()) return fail(kIllegalArgument, "Reflection enum constructor");
        ensureClassInitialized(member->owner, member->target_loader);
        if (execution().exception_pending || hasError()) return Value();
        instance = Value::makeObject(newObjectForLoader(member->owner, member->target_loader));
        parameters.insert(parameters.begin(), instance);
    } else if (requires_receiver && !target.method->isPrivate()) {
        if (auto override = dex_bundle_.findMethod(receiver_class, member->name, target.method->descriptor)) target = override;
    }

    auto* invocation_loader = member->target_loader;
    if (!constructor && !member->is_static && receiver_object != nullptr) {
        invocation_loader = loaderForClassName(target.method->class_name,
                                               receiver_object->defining_loader);
        if (execution().exception_pending) return Value();
        if (invocation_loader == nullptr) invocation_loader = receiver_object->defining_loader;
    }
    const auto result = invoke(target, parameters, invocation_loader);
    if (execution().exception_pending) {
        const auto cause = execution().pending_exception;
        throwException(kInvocationTarget, "Reflective invocation threw");
        if (auto* wrapper = asJavaObject(execution().pending_exception)) wrapper->setField("target", cause);
        return Value();
    }
    if (hasError()) return Value();
    if (constructor) return instance;
    Value boxed;
    adaptDynamicValue(result, target.method->return_type, "Ljava/lang/Object;", boxed);
    return boxed;
}

} // namespace tvbox
