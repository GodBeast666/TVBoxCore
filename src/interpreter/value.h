#pragma once
#include <cstdint>
#include <string>
#include <typeinfo>
#include <memory>
#include <vector>
#include <unordered_map>

namespace tvbox {

// 前向声明
class JavaObject;
class Value;

// Receives every heap reference an object holds; see JavaObject::traceReferences.
class HeapTracer {
public:
    virtual ~HeapTracer() = default;
    virtual void visit(const JavaObject* object) = 0;
    void visit(const Value& value);
};

// Java 值类型枚举
enum class ValueType {
    VOID,           // void
    BOOLEAN,        // boolean
    BYTE,           // byte
    CHAR,           // char
    SHORT,          // short
    INT,            // int
    LONG,           // long
    FLOAT,          // float
    DOUBLE,         // double
    OBJECT,         // Object 引用
    ARRAY,          // 数组引用
    STRING          // String (特殊处理)
};

// Java 值容器
class Value {
public:
    ValueType type;
    
    union {
        bool z;         // boolean
        int8_t b;       // byte
        uint16_t c;     // char
        int16_t s;      // short
        int32_t i;      // int
        int64_t j;      // long
        float f;        // float
        double d;       // double
        void* ptr;      // Object/Array 指针
    } data;
    
    // 构造函数
    Value() : type(ValueType::VOID) { data.j = 0; }
    explicit Value(ValueType t) : type(t) { data.j = 0; }
    
    // 静态工厂方法
    static Value makeVoid() { return Value(ValueType::VOID); }
    static Value makeBool(bool v) { Value val(ValueType::BOOLEAN); val.data.z = v; return val; }
    static Value makeInt(int32_t v) { Value val(ValueType::INT); val.data.i = v; return val; }
    static Value makeLong(int64_t v) { Value val(ValueType::LONG); val.data.j = v; return val; }
    static Value makeFloat(float v) { Value val(ValueType::FLOAT); val.data.f = v; return val; }
    static Value makeDouble(double v) { Value val(ValueType::DOUBLE); val.data.d = v; return val; }
    static Value makeString(std::string s);
    static Value makeObject(void* obj) { Value val(ValueType::OBJECT); val.data.ptr = obj; return val; }
    static Value makeArray(void* arr) { Value val(ValueType::ARRAY); val.data.ptr = arr; return val; }
    
    // 类型转换
    bool asBool() const {
        switch (type) {
            case ValueType::BOOLEAN: return data.z;
            case ValueType::INT: return data.i != 0;
            case ValueType::LONG: return data.j != 0;
            default: return false;
        }
    }
    int32_t asInt() const {
        switch (type) {
            case ValueType::BOOLEAN: return data.z ? 1 : 0;
            case ValueType::BYTE: return data.b;
            case ValueType::CHAR: return data.c;
            case ValueType::SHORT: return data.s;
            case ValueType::INT: return data.i;
            case ValueType::LONG: return static_cast<int32_t>(data.j);
            case ValueType::FLOAT: return static_cast<int32_t>(data.f);
            case ValueType::DOUBLE: return static_cast<int32_t>(data.d);
            default: return 0;
        }
    }
    int64_t asLong() const {
        switch (type) {
            case ValueType::BOOLEAN: return data.z ? 1 : 0;
            case ValueType::BYTE: return data.b;
            case ValueType::CHAR: return data.c;
            case ValueType::SHORT: return data.s;
            case ValueType::INT: return data.i;
            case ValueType::LONG: return data.j;
            case ValueType::FLOAT: return static_cast<int64_t>(data.f);
            case ValueType::DOUBLE: return static_cast<int64_t>(data.d);
            default: return 0;
        }
    }
    float asFloat() const;
    double asDouble() const;
    std::string asString() const;
    const std::string& stringValue() const;
    // Opaque identity for reference comparisons and locking; never dereference as JavaObject.
    const void* referenceIdentity() const {
        return type == ValueType::STRING ? static_cast<const void*>(string_.get()) : asObject();
    }
    bool soleStringOwner() const { return string_.use_count() == 1; }
    bool hasSameStringIdentity(const Value& other) const {
        return type == ValueType::STRING && other.type == ValueType::STRING && string_ == other.string_;
    }
    const std::u16string& stringUnits(std::u16string& scratch) const;
    void* asObject() const {
        return type == ValueType::OBJECT || type == ValueType::ARRAY ? data.ptr : nullptr;
    }
    
    // 判断
    bool isNull() const {
        return (type == ValueType::OBJECT || type == ValueType::ARRAY) && data.ptr == nullptr;
    }
    bool isNumeric() const;
    bool isReference() const {
        return type == ValueType::OBJECT || type == ValueType::ARRAY || type == ValueType::STRING;
    }
    
    // 调试输出
    std::string toString() const;

private:
    struct StringData;
    // Immutable text shared by copies; registers copy one pointer instead of a std::string.
    std::shared_ptr<StringData> string_;
};

// Java Object 基类（所有 Java 对象的基类）
class JavaObject {
public:
    std::string class_name;  // 类名 (如 "Ljava/lang/String;")
    JavaObject* defining_loader = nullptr;
#ifdef TVBOX_TRACE_SPIDER_RECEIVERS
    const uint64_t diagnostic_id;
#endif
    // Set only by the interpreter's lambda object type; lets hot paths skip dynamic_cast.
    bool lambda_object = false;
    // Reserved VM slot (not a DEX field); host snapshots copy it via setField.
    static constexpr auto kWeakReferent = "<weak-referent>";
    bool has_weak_referent = false;
    
    // 字段存储
    std::unordered_map<std::string, Value> fields;

    // Collector mark: equals the heap's current epoch once the object is known to be live.
    mutable uint32_t gc_mark = 0;
    
    JavaObject(const std::string& cls_name);
    virtual ~JavaObject();
    
    // 字段访问
    void setField(const std::string& name, const Value& value);
    Value getField(const std::string& name) const;
    bool hasField(const std::string& name) const;
    
    // 虚方法（供子类重写）
    virtual std::string toString() const;
    virtual int32_t hashCode() const;
    virtual bool equals(const JavaObject* other) const;

    // Reports every heap reference held by this object. Returns false when the dynamic type has
    // not declared its references; the collector then keeps every object.
    virtual bool traceReferences(HeapTracer& tracer) const;

protected:
    void traceObjectFields(HeapTracer& tracer) const;
};

// Java 数组
class JavaArray : public JavaObject {
public:
    std::vector<Value> elements;
    ValueType element_type;
    std::vector<int8_t> bytes;
    static size_t maxLength(ValueType type) {
        return (128u << 20) / (type == ValueType::BYTE ? sizeof(int8_t) : sizeof(Value));
    }
    size_t storageBytes() const { return bytes.capacity() + elements.capacity() * sizeof(Value); }
    
    JavaArray(ValueType elem_type, size_t size);
    // Uses class_name as given; callers that know the descriptor skip the default name.
    JavaArray(ValueType elem_type, size_t size, const std::string& class_name);
    ~JavaArray() override;
    
    size_t length() const;
    Value get(size_t index) const;
    void set(size_t index, const Value& value);
    bool traceReferences(HeapTracer& tracer) const override;
};

// Java String 对象
class JavaString : public JavaObject {
public:
    std::string value;
    
    explicit JavaString(const std::string& str);
    ~JavaString() override;
    
    std::string toString() const override;
    int32_t hashCode() const override;
    bool equals(const JavaObject* other) const override;
    
    // String 方法
    int32_t length() const;
    char charAt(int32_t index) const;
    bool contains(const std::string& substr) const;
    std::string substring(int32_t start, int32_t end = -1) const;
    std::string toLowerCase() const;
    std::string toUpperCase() const;
    std::string trim() const;
    std::string replace(const std::string& target, const std::string& replacement) const;
    std::vector<std::string> split(const std::string& regex) const;
    bool startsWith(const std::string& prefix) const;
    bool endsWith(const std::string& suffix) const;
    int32_t indexOf(const std::string& str) const;
    bool traceReferences(HeapTracer& tracer) const override;
};

// Java StringBuilder
class JavaStringBuilder : public JavaObject {
public:
    std::string buffer;
    
    JavaStringBuilder();
    explicit JavaStringBuilder(const std::string& str);
    ~JavaStringBuilder() override;
    
    JavaStringBuilder* append(const std::string& str);
    JavaStringBuilder* append(int32_t value);
    JavaStringBuilder* append(int64_t value);
    JavaStringBuilder* append(double value);
    JavaStringBuilder* append(const JavaObject* obj);
    
    std::string toString() const override;
    int32_t length() const;
    void setLength(int32_t len);
    bool traceReferences(HeapTracer& tracer) const override;
};

// Java List
class JavaList : public JavaObject {
    std::vector<Value> owned_items_;

public:
    std::vector<Value>& items;
    const bool fixed_size;
    JavaArray* const backing_array;
    
    JavaList();
    explicit JavaList(JavaArray& backing);
    JavaList(const JavaList&) = delete;
    JavaList& operator=(const JavaList&) = delete;
    ~JavaList() override;
    
    void add(const Value& value);
    void add(size_t index, const Value& value);
    Value get(size_t index) const;
    void set(size_t index, const Value& value);
    void remove(size_t index);
    size_t size() const;
    bool isEmpty() const;
    void clear();
    bool contains(const Value& value) const;
    bool traceReferences(HeapTracer& tracer) const override;
};

// Java Map
class JavaMap : public JavaObject {
public:
    std::unordered_map<std::string, Value> entries;
    bool insertion_ordered = false;
    bool access_ordered = false;
    
    JavaMap();
    ~JavaMap() override;
    
    void put(const std::string& key, const Value& value);
    Value get(const std::string& key) const;
    void recordAccess(const std::string& key);
    const std::string* eldestKey() const;
    bool containsKey(const std::string& key) const;
    void remove(const std::string& key);
    size_t size() const;
    bool isEmpty() const;
    void clear();
    std::vector<std::string> keySet() const;
    bool traceReferences(HeapTracer& tracer) const override;

    // String keys retain the existing fast path. Object keys keep their original
    // reference, with an internal slot ID and the Java hash captured at insertion.
    std::string addObjectKey(int32_t hash, const Value& key);
    std::vector<std::string> objectKeySlots(int32_t hash) const;
    Value objectKey(const std::string& slot) const;
    bool hasObjectKeys() const { return !object_keys_.empty(); }

private:
    struct ObjectKey { int32_t hash; Value value; };
    std::unordered_map<std::string, ObjectKey> object_keys_;
    std::unordered_multimap<int32_t, std::string> object_slots_;
    uint64_t next_object_key_ = 0;
    std::vector<std::string> insertion_order_;
};

} // namespace tvbox
